#!/bin/bash
# MPI PID Cleaner end-to-end test.
#
# Run as root AFTER starting the LocalTasker hub service with a config.ini that
# contains a [pidclean.mpi] section pointing at an installed mpiexec.hydra.
# The script tests against the ALREADY RUNNING daemon (it never starts/stops it):
#
#   1. unowned multi-rank MPI job (same user/group/exe as whitelist, no
#      LocalTasker job) -> its whole process tree must be cleaned up;
#   2. LocalTasker-managed multi-rank MPI job -> must stay alive (cgroup-owned);
#   3. same select/group but non-whitelisted executable -> must stay alive;
#   4. optional wrong-group process -> must stay alive.
#
# It uses the repository's local MPI program tools/mpi_pi.c (compiled into a
# temp directory) with multiple ranks. Usage:
#
#   sudo ./tools/pidclean-selftest.sh
#   sudo ./tools/pidclean-selftest.sh > /tmp/pidclean-result.txt 2>&1
#
# Environment:
#   LT_SOCKET            socket of the running service (otherwise detected)
#   LT_CONFIG            config.ini path (otherwise from the hub cmdline/exe dir)
#   PIDCLEAN_TEST_RANKS  MPI ranks to launch (default 2)
#   PIDCLEAN_TEST_WAIT   max seconds to wait for cleanup (default 2*60+timeout+20)

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
OWNER_UID=${SUDO_UID:-$(stat -c %u "$REPO")}
OWNER_GID=${SUDO_GID:-$(stat -c %g "$REPO")}
WORK=$(mktemp -d /tmp/pidclean-selftest.XXXXXX)
CHMOD_OK=0
PASS=0
FAIL=0
SKIP=0
BASE_TOKEN="pidclean_$$"
TOKEN="$BASE_TOKEN"
JOB_ID=""
KEEP_ARTIFACTS=0

ok()   { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
skip() { SKIP=$((SKIP+1)); printf '  skip  %s\n' "$1"; }
hdr()  { printf '\n=== %s ===\n' "$1"; }

hand_back_artifacts() {
    [ -e "$WORK" ] || return 0
    # Hand kept artifacts back to the invoking user so they need no sudo to
    # inspect or delete them later.
    chown -R "$OWNER_UID:$OWNER_GID" "$WORK" 2>/dev/null || true
    chmod -R u+rwX,go+rX "$WORK" 2>/dev/null || true
}

cleanup() {
    if [ "$KEEP_ARTIFACTS" != "1" ]; then
        # Kill test processes we spawned (by unique argv token or pids).
        local f pid cmd
        for f in /proc/[0-9]*/cmdline; do
            [ -r "$f" ] || continue
            pid=${f#/proc/}; pid=${pid%/cmdline}
            cmd=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
            case "$cmd" in
                *"$BASE_TOKEN"*) kill -KILL "$pid" 2>/dev/null || true ;;
            esac
        done
        if [ -n "$JOB_ID" ] && [ -n "${CLIENT:-}" ]; then
            env LT_SOCKET="${SOCKET:-}" "$CLIENT" -k "$JOB_ID" >/dev/null 2>&1 || true
        fi
        if [ "${FAIL:-0}" -eq 0 ]; then
            rm -rf "$WORK"
        else
            hand_back_artifacts
            echo "artifacts kept for debugging: $WORK"
        fi
    else
        hand_back_artifacts
        echo "artifacts kept in $WORK"
    fi
}
trap cleanup EXIT INT TERM

if [ "$(id -u)" != "0" ]; then
    echo "This root-level test must be run as root (needs the running root hub and setpriv)." >&2
    exit 2
fi

hdr "Locate running LocalTasker hub"
HUB_PID=""
for d in /proc/[0-9]*; do
    [ -r "$d/exe" ] || continue
    exe=$(readlink "$d/exe" 2>/dev/null) || continue
    case "$exe" in
        */local-taskerhub|*/local-taskerhub-debug)
            pid=${d#/proc/}
            [ "$pid" = "$$" ] && continue
            case "$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)" in
                *pidclean-selftest*) continue ;;
            esac
            HUB_PID=$pid
            HUB_EXE=$exe
            break
            ;;
    esac
done
if [ -z "$HUB_PID" ]; then
    echo "No running local-taskerhub found. Start the service first." >&2
    exit 2
fi
echo "  hub pid=$HUB_PID exe=$HUB_EXE"
echo "  cmdline: $(tr '\0' ' ' < /proc/$HUB_PID/cmdline)"

if ! strings "$HUB_EXE" 2>/dev/null | grep -q 'MPI PID Cleaner started'; then
    echo "WARNING: this hub binary does not contain the PID Cleaner (built with PID_CLEANER=0?)" >&2
fi
if ! strings "$HUB_EXE" 2>/dev/null | grep -q 'ENABLE_PID_CLEANER' 2>/dev/null; then
    : # symbol names may be stripped; behavior tests below decide
fi

CLIENT=""
CLIENT_CAND=$(dirname "$HUB_EXE")/$(basename "$HUB_EXE" | sed 's/hub/client/')
if [ -x "$CLIENT_CAND" ]; then
    CLIENT=$CLIENT_CAND
elif command -v "${CLIENT_CAND##*/}" >/dev/null 2>&1; then
    CLIENT=$(command -v "${CLIENT_CAND##*/}")
elif [ -x "$REPO/local-tasker" ]; then
    CLIENT=$REPO/local-tasker
fi
if [ -z "$CLIENT" ] || [ ! -x "$CLIENT" ]; then
    echo "Cannot find matching local-tasker client binary" >&2
    exit 2
fi
echo "  client=$CLIENT"

# Socket
SOCKET="${LT_SOCKET:-}"
if [ -z "$SOCKET" ]; then
    envsock=$(tr '\0' '\n' < /proc/$HUB_PID/environ 2>/dev/null | sed -n 's/^LT_SOCKET=//p' | head -1)
    if [ -n "$envsock" ]; then
        SOCKET=$envsock
    elif [ -S /tmp/socket-lt.root ]; then
        SOCKET=/tmp/socket-lt.root
    elif [ -S /tmp/socket-lt.debug ]; then
        SOCKET=/tmp/socket-lt.debug
    fi
fi
if [ -z "$SOCKET" ] || [ ! -S "$SOCKET" ]; then
    echo "Cannot locate the running server socket (set LT_SOCKET)" >&2
    exit 2
fi
echo "  socket=$SOCKET"
export LT_SOCKET="$SOCKET"

# Config path: --config on cmdline, else next to exe; LT_CONFIG overrides.
CONFIG="${LT_CONFIG:-}"
if [ -z "$CONFIG" ]; then
    mapfile -t ARGS < <(tr '\0' '\n' < /proc/$HUB_PID/cmdline)
    for ((i=0; i<${#ARGS[@]}; i++)); do
        if [ "${ARGS[$i]}" = "--config" ] && [ $((i+1)) -lt ${#ARGS[@]} ]; then
            CONFIG=${ARGS[$((i+1))]}
            break
        fi
        case "${ARGS[$i]}" in
            --config=*) CONFIG=${ARGS[$i]#--config=}; break ;;
        esac
    done
    [ -z "$CONFIG" ] && CONFIG=$(dirname "$HUB_EXE")/config.ini
fi
echo "  config=$CONFIG"
if [ ! -r "$CONFIG" ]; then
    echo "Cannot read config $CONFIG" >&2
    exit 2
fi

hdr "Parse [pidclean.mpi] configuration"
python3 - "$CONFIG" <<'PY' > "$WORK/cfg.env"
import shlex, sys
path = sys.argv[1]
section = None
keys = {}
paths = []
seen = False
collect = False
for raw in open(path, encoding="utf-8", errors="replace").read().splitlines():
    line = raw.strip()
    if not line or line.startswith("#") or line.startswith(";"):
        continue
    if line.startswith("[") and "]" in line:
        name = line[1:line.index("]")].strip()
        section = name
        collect = False
        if name == "pidclean.mpi":
            seen = True
        continue
    if section != "pidclean.mpi":
        continue
    if "=" not in line:
        if collect:
            paths.append(line)
        continue
    key, _, val = line.partition("=")
    key = key.strip()
    val = val.strip()
    # strip inline comment
    for i in range(len(val)):
        if val[i] in "#;" and i > 0 and val[i-1].isspace():
            val = val[:i].strip()
            break
    if key == "path":
        paths = []
        see_path = True
        collect = True
        if val:
            paths.append(val)
    else:
        collect = False
        if len(val) >= 2 and val[0] == val[-1] and val[0] in "\"'":
            val = val[1:-1]
        keys[key] = val
print("CFG_SEEN=" + ("1" if seen else "0"))
print("CFG_SELECT=" + shlex.quote(keys.get("select", "")))
print("CFG_TIMEOUT=" + shlex.quote(keys.get("timeout", "")))
print("CFG_GROUP=" + shlex.quote(keys.get("group", "")))
print("CFG_PATH_COUNT=" + str(len(paths)))
for i, p in enumerate(paths):
    print(f"CFG_PATH_{i}=" + shlex.quote(p))
PY
# shellcheck disable=SC1090
. "$WORK/cfg.env"
echo "  section present=$CFG_SEEN select=$CFG_SELECT timeout=$CFG_TIMEOUT group=$CFG_GROUP paths=$CFG_PATH_COUNT"
if [ "$CFG_SEEN" != "1" ] || [ -z "$CFG_SELECT" ] || [ -z "$CFG_TIMEOUT" ] || \
   [ -z "$CFG_GROUP" ] || [ "$CFG_PATH_COUNT" -eq 0 ]; then
    echo "Config lacks an active [pidclean.mpi] section (need select/timeout/group/non-empty path)." >&2
    echo "The running service may also have been started before this section was added; restart it." >&2
    exit 2
fi

MPIEXEC=""
for ((i=0; i<CFG_PATH_COUNT; i++)); do
    eval "p=\${CFG_PATH_$i:-}"
    if [ -n "$p" ] && [ -x "$p" ]; then
        MPIEXEC=$p
        break
    fi
done
if [ -z "$MPIEXEC" ]; then
    echo "No executable path from [pidclean.mpi] exists on this host:" >&2
    for ((i=0; i<CFG_PATH_COUNT; i++)); do
        eval "p=\${CFG_PATH_$i:-}"
        echo "    $p" >&2
    done
    exit 2
fi
echo "  using mpiexec=$MPIEXEC"
MPI_PREFIX=$(dirname "$(dirname "$MPIEXEC")")
MPI_LIB=""
for cand in "$MPI_PREFIX/lib" "$MPI_PREFIX/lib/release"; do
    if ls "$cand"/libmpi.so* >/dev/null 2>&1; then
        MPI_LIB=$cand
        break
    fi
done
LD_LIB="$MPI_LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
echo "  MPI lib=$MPI_LIB"

# Pick a test user that belongs to CFG_GROUP.
GROUP_GID=$(getent group "$CFG_GROUP" | awk -F: '{print $3}')
if [ -z "$GROUP_GID" ]; then
    echo "Configured group '$CFG_GROUP' does not exist" >&2
    exit 2
fi
GROUP_MEMBERS=$(getent group "$CFG_GROUP" | awk -F: '{print $4}')
TEST_USER=""
if id -nG kylin 2>/dev/null | tr ' ' '\n' | grep -qx "$CFG_GROUP"; then
    TEST_USER=kylin
else
    for u in ${GROUP_MEMBERS//,/ }; do
        if id "$u" >/dev/null 2>&1; then TEST_USER=$u; break; fi
    done
    if [ -z "$TEST_USER" ]; then
        TEST_USER=$(getent passwd | awk -F: -v g="$GROUP_GID" '$4==g {print $1; exit}')
    fi
fi
if [ -z "$TEST_USER" ]; then
    if [ "$GROUP_GID" = "0" ]; then
        TEST_USER=root
    else
        echo "No local user belongs to configured group '$CFG_GROUP' (gid $GROUP_GID)" >&2
        exit 2
    fi
fi
TEST_UID=$(id -u "$TEST_USER")
TEST_GID=$(id -g "$TEST_USER")
echo "  group=$CFG_GROUP gid=$GROUP_GID test_user=$TEST_USER (uid=$TEST_UID)"

# Build/obtain local multi-core MPI program into the temp directory.
MPI_PI="$WORK/mpi_pi"
if [ -x "$REPO/tools/mpi_pi" ]; then
    cp "$REPO/tools/mpi_pi" "$MPI_PI"
    chmod 755 "$MPI_PI"
    ok "reusing local MPI program tools/mpi_pi"
else
    cc -O2 -fopenmp -I"$MPI_PREFIX/include" -L"$MPI_LIB" \
       -Wl,-rpath,"$MPI_LIB" -o "$MPI_PI" "$REPO/tools/mpi_pi.c" \
       -lmpi -lpthread -lm 2>"$WORK/cc.err"
    if [ $? -ne 0 ] || [ ! -x "$MPI_PI" ]; then
        echo "Failed to build local MPI program:" >&2
        cat "$WORK/cc.err" >&2
        exit 2
    fi
    chmod 755 "$MPI_PI"
    ok "built local MPI program from tools/mpi_pi.c"
fi
RANKS=${PIDCLEAN_TEST_RANKS:-2}
echo "  local MPI program=$MPI_PI ranks=$RANKS (multi-core)"

# Drop-privilege launcher helper (execs target directly so $! is its PID).
AS_UID=${TEST_UID}
AS_GID=${TEST_GID}
AS_HOME="$WORK/home-$TEST_USER"
mkdir -p "$AS_HOME"; chown "$TEST_UID:$TEST_GID" "$AS_HOME" 2>/dev/null || true
chmod 777 "$WORK"
cd "$WORK" || exit 2

launch_as_test_user() {
    if [ "$AS_UID" = "0" ]; then
        env HOME="$AS_HOME" LD_LIBRARY_PATH="$LD_LIB" "$@"
    else
        setpriv --reuid="$AS_UID" --regid="$AS_GID" --init-groups -- \
            env HOME="$AS_HOME" LD_LIBRARY_PATH="$LD_LIB" "$@"
    fi
}
launch_as_other_user() {
    local uid=$1 gid=$2 home=$3; shift 3
    setpriv --reuid="$uid" --regid="$gid" --clear-groups -- \
        env HOME="$home" LD_LIBRARY_PATH="$LD_LIB" "$@"
}

token_pids() {
    local out="" f pid cmd
    for f in /proc/[0-9]*/cmdline; do
        [ -r "$f" ] || continue
        pid=${f#/proc/}; pid=${pid%/cmdline}
        [ "$pid" = "$$" ] && continue
        cmd=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
        case "$cmd" in
            *"$TOKEN"*) out="$out $pid" ;;
        esac
    done
    echo "${out# }"
}
token_count() {
    local n=0 p
    for p in $(token_pids); do n=$((n+1)); done
    echo "$n"
}

# Verify the service is reachable with the client first.
if ! env LT_SOCKET="$SOCKET" "$CLIENT" -l >/dev/null 2>&1; then
    echo "Client cannot talk to the running service at $SOCKET" >&2
    exit 2
fi

# A copy with a matching process name prefix but a non-whitelisted path.
cp /bin/sh "$WORK/mpiexec.notwhite"
chmod 755 "$WORK/mpiexec.notwhite"
mkdir -p "$WORK/nonwhite-home" "$WORK/other-home"
chown "$TEST_UID:$TEST_GID" "$WORK/nonwhite-home" 2>/dev/null || true
chmod 777 "$WORK/nonwhite-home" "$WORK/other-home"

hdr "Start concurrent test processes"

# 1. Unowned MPI launcher + ranks belonging to configured group.
TOKEN="$BASE_TOKEN-u"
launch_as_test_user "$MPIEXEC" -n "$RANKS" "$MPI_PI" 400 "$TOKEN" \
    >"$WORK/unowned.log" 2>&1 &
UNOWNED_WRAPPER=$!
sleep 1
UNOWNED_PIDS=$(token_pids)
UNOWNED_COUNT=$(token_count)
echo "  [unowned]      pid(s) before: $UNOWNED_PIDS (count=$UNOWNED_COUNT)"
if [ "$UNOWNED_COUNT" -lt 2 ]; then
    bad "unowned MPI test did not start multiple processes (see unowned.log)"
    sed -n '1,15p' "$WORK/unowned.log" | sed 's/^/      /'
else
    ok "unowned multi-rank MPI test started ($UNOWNED_COUNT processes)"
fi

# 2. LocalTasker-managed MPI job (same executable, group and args).
TOKEN="$BASE_TOKEN-m"
JOB_OUT=$(env LT_SOCKET="$SOCKET" setpriv --reuid="$AS_UID" --regid="$AS_GID" \
    --init-groups -- env HOME="$AS_HOME" LT_SOCKET="$SOCKET" \
    LD_LIBRARY_PATH="$LD_LIB" \
    "$CLIENT" "$MPIEXEC" -n "$RANKS" "$MPI_PI" 400 "$TOKEN" 2>&1)
JOB_ID=$(printf '%s\n' "$JOB_OUT" | sed -n 's/^New JobID: //p' | head -1)
# Wait briefly until the MPI launcher/ranks actually appear (not just the
# detached local-tasker client whose cmdline also carries the token).
MANAGED_COUNT=0
for _ in 1 2 3 4 5 6 7 8 9 10; do
    sleep 1
    MANAGED_COUNT=$(token_count)
    [ "$MANAGED_COUNT" -ge 3 ] && break
done
MANAGED_PIDS=$(token_pids)
echo "  [managed]      job=$JOB_ID pid(s): $MANAGED_PIDS (count=$MANAGED_COUNT)"
if [ -z "$JOB_ID" ] || [ "$MANAGED_COUNT" -lt 2 ]; then
    bad "managed LocalTasker MPI job did not start"
    echo "$JOB_OUT" | sed -n '1,10p' | sed 's/^/      /'
else
    ok "managed multi-rank MPI job $JOB_ID started ($MANAGED_COUNT processes)"
fi

# 3. Same process name/group but non-whitelisted executable path.
TOKEN="$BASE_TOKEN-w"
launch_as_test_user "$WORK/mpiexec.notwhite" -c "sleep 400; : $TOKEN" \
    >"$WORK/nonwhite.log" 2>&1 &
NONWHITE_WRAPPER=$!
sleep 1
NONWHITE_PIDS=$(token_pids)
NONWHITE_COUNT=$(token_count)
echo "  [path-filter]  pid(s): $NONWHITE_PIDS (count=$NONWHITE_COUNT)"
if [ "$NONWHITE_COUNT" -lt 1 ]; then
    bad "non-whitelisted path test did not start"
    sed -n '1,10p' "$WORK/nonwhite.log" | sed 's/^/      /'
else
    ok "non-whitelisted-path process started"
fi

# 4. Optional wrong-group test (nobody if available and not in target group).
OTHER_UID=""
OTHER_GID=""
OTHER_HOME="$WORK/other-home"
if id nobody >/dev/null 2>&1; then
    ouid=$(id -u nobody); ogid=$(id -g nobody)
    if [ "$ouid" != "$TEST_UID" ] && ! id -nG nobody 2>/dev/null | tr ' ' '\n' | grep -qx "$CFG_GROUP"; then
        OTHER_UID=$ouid; OTHER_GID=$ogid
        chown "$OTHER_UID:$OTHER_GID" "$OTHER_HOME" 2>/dev/null || true
    fi
fi
OTHER_TOKEN="$BASE_TOKEN-g"
if [ -n "$OTHER_UID" ]; then
    TOKEN="$OTHER_TOKEN"
    launch_as_other_user "$OTHER_UID" "$OTHER_GID" "$OTHER_HOME" \
        "$MPIEXEC" -n "$RANKS" "$MPI_PI" 400 "$TOKEN" \
        >"$WORK/other.log" 2>&1 &
    OTHER_WRAPPER=$!
    sleep 1
    OTHER_PIDS=$(token_pids)
    OTHER_COUNT=$(token_count)
    echo "  [wrong-group]  uid=$OTHER_UID pid(s): $OTHER_PIDS (count=$OTHER_COUNT)"
    if [ "$OTHER_COUNT" -lt 2 ]; then
        skip "wrong-group MPI test did not start (see other.log)"
        sed -n '1,10p' "$WORK/other.log" | sed 's/^/      /'
    else
        ok "wrong-group multi-rank MPI test started"
    fi
    OTHER_STARTED=1
else
    skip "no suitable other user for wrong-group test"
    OTHER_STARTED=0
fi

# Restore token vars for later checks (TOKEN was modified for wrong group).
U_TOKEN="$BASE_TOKEN-u"
M_TOKEN="$BASE_TOKEN-m"
W_TOKEN="$BASE_TOKEN-w"
G_TOKEN="$OTHER_TOKEN"

hdr "Wait for cleanup window (scan every 60s; timeout=${CFG_TIMEOUT}s)"
TIMEOUT_INT=${CFG_TIMEOUT//[^0-9]/}
MAX_WAIT=${PIDCLEAN_TEST_WAIT:-$((2*60 + TIMEOUT_INT + 20))}
echo "  max wait=${MAX_WAIT}s; polling every 2s"
start_ts=$(date +%s)
UNOWNED_GONE=0
while :; do
    now=$(date +%s); elapsed=$((now - start_ts))
    ucount=0
    for f in /proc/[0-9]*/cmdline; do
        [ -r "$f" ] || continue
        cmd=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
        case "$cmd" in *"$U_TOKEN"*) ucount=$((ucount+1)) ;; esac
    done
    if [ "$ucount" -eq 0 ]; then
        UNOWNED_GONE=1
        echo "  unowned MPI processes disappeared after ${elapsed}s"
        break
    fi
    if [ "$elapsed" -ge "$MAX_WAIT" ]; then
        echo "  unowned MPI processes still present after ${elapsed}s"
        break
    fi
    sleep 2
done

hdr "Verify results"

# 1. Unowned tree must be fully gone.
if [ "$UNOWNED_GONE" = "1" ]; then
    ok "unowned MPI launcher + all MPI ranks were cleaned up"
else
    bad "unowned MPI process tree was NOT cleaned up within ${MAX_WAIT}s"
    for f in /proc/[0-9]*/cmdline; do
        [ -r "$f" ] || continue
        pid=${f#/proc/}; pid=${pid%/cmdline}
        cmd=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
        case "$cmd" in *"$U_TOKEN"*) echo "      pid=$pid $(echo "$cmd" | cut -c1-120)" ;; esac
    done
fi

# 2. Managed job must still be alive (and its job state running).
mcount=0
for f in /proc/[0-9]*/cmdline; do
    [ -r "$f" ] || continue
    cmd=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
    case "$cmd" in *"$M_TOKEN"*) mcount=$((mcount+1)) ;; esac
done
jstate=""
if [ -n "$JOB_ID" ]; then
    jstate=$(env LT_SOCKET="$SOCKET" "$CLIENT" -s "$JOB_ID" 2>/dev/null | tr -d '\r\n')
fi
if [ "$mcount" -ge 2 ] && [ "$jstate" = "running" ]; then
    ok "LocalTasker-managed MPI job $JOB_ID survived (state=$jstate, processes=$mcount)"
else
    bad "managed MPI job was affected (state='$jstate', processes=$mcount, job=$JOB_ID)"
    if [ -n "$JOB_ID" ]; then
        jout=$(env LT_SOCKET="$SOCKET" "$CLIENT" -o "$JOB_ID" 2>/dev/null)
        if [ -n "$jout" ] && [ -f "$jout" ]; then
            echo "      job output ($jout):"
            sed -n '1,25p' "$jout" | sed 's/^/        /'
        fi
    fi
fi

# 3. Non-whitelisted path process must still be alive.
wcount=0
for f in /proc/[0-9]*/cmdline; do
    [ -r "$f" ] || continue
    cmd=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
    case "$cmd" in *"$W_TOKEN"*) wcount=$((wcount+1)) ;; esac
done
if [ "$wcount" -ge 1 ]; then
    ok "non-whitelisted executable path was ignored"
else
    bad "non-whitelisted executable path was killed (should be skipped)"
fi

# 4. Wrong-group process must still be alive (if it started).
if [ "${OTHER_STARTED:-0}" = "1" ]; then
    gcount=0
    for f in /proc/[0-9]*/cmdline; do
        [ -r "$f" ] || continue
        cmd=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
        case "$cmd" in *"$G_TOKEN"*) gcount=$((gcount+1)) ;; esac
    done
    if [ "$gcount" -ge 2 ]; then
        ok "wrong-group MPI process tree was ignored"
    else
        bad "wrong-group MPI process tree was killed (should be skipped)"
    fi
fi

# Job kill cleanup sanity.
if [ -n "$JOB_ID" ]; then
    env LT_SOCKET="$SOCKET" "$CLIENT" -k "$JOB_ID" >/dev/null 2>&1 || true
    sleep 1
    jstate2=$(env LT_SOCKET="$SOCKET" "$CLIENT" -s "$JOB_ID" 2>/dev/null | tr -d '\r\n')
    case "$jstate2" in
        running) bad "test job $JOB_ID could not be killed" ;;
        *) ok "test job $JOB_ID cleaned up (state=$jstate2)" ;;
    esac
fi

hdr "Server output / diagnostics"
# If the hub's stdout is a regular file (e.g. started with > server.log), show
# the relevant tail so the result file contains the pidclean evidence.
OUT_TARGET=$(readlink "/proc/$HUB_PID/fd/1" 2>/dev/null || true)
if [ -n "$OUT_TARGET" ] && [ -f "$OUT_TARGET" ]; then
    echo "  hub stdout file: $OUT_TARGET (pidclean lines):"
    grep -a '\[pidclean\]' "$OUT_TARGET" 2>/dev/null | tail -n 40 | sed 's/^/    /'
else
    echo "  hub stdout is not a regular file ($OUT_TARGET); pidclean lines go to the service log."
fi
if [ -f "${SOCKET}.error" ]; then
    echo "  ${SOCKET}.error tail:"
    tail -n 10 "${SOCKET}.error" | sed 's/^/    /'
fi

hdr "Summary"
echo "  pass=$PASS fail=$FAIL skip=$SKIP"
[ "$FAIL" -eq 0 ] || exit 1
