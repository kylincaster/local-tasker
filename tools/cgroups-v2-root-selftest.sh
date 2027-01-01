#!/bin/bash
# Real cgroups v2 end-to-end selftest (needs root and a cgroups v2 kernel).
#
# This exercises the actual container filesystem in /sys/fs/cgroup:
#   - v2 CPU quota (cpu.max), CPU binding (cpuset.cpus/mems)
#   - PID acquisition: -i PID, -M json PID, --find-by-pid, cgroup.procs
#   - --pause / --cont through cgroup.freeze + cgroup.events
#   - crash/restart recovery of PAUSED and RUNNING jobs
#   - MPI PID Cleaner on v2: cgroup.procs membership vs. unowned cleanup
#
# It builds a private test binary set (own object dir, own temp path, PID
# Cleaner scan interval 2s), starts a server on its own socket/config/DB with a
# high first job ID, and never touches /tmp/socket-lt.root.
#
# IMPORTANT: stop any production local-taskerhub before running, because the
# server's restart recovery scans all LOCALTASKER_* cgroups. The script refuses
# to run while another local-taskerhub is alive unless
# LT_V2_TEST_ALLOW_RUNNING_HUB=1 is set.
#
# Usage:
#   sudo ./tools/cgroups-v2-root-selftest.sh
#   KEEP=0 sudo ./tools/cgroups-v2-root-selftest.sh   # delete temp dir after test
#
# Artifacts (server.log, socket.root.error, config.ini, SQLite DB, runner logs)
# are kept by default in a directory under the repository/current directory,
# NOT in /tmp. Override the base directory with LT_V2_TEST_OUTDIR.
#
# Exit status: 0 on pass, 1 on test failure, 2 on environment/setup error.

set -u
umask 022

REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 2

if [ "$(id -u)" != "0" ]; then
    echo "This test must be run as root (real cgroups v2)." >&2
    exit 2
fi

if [ ! -e /sys/fs/cgroup/cgroup.controllers ]; then
    echo "Not a cgroups v2 host: /sys/fs/cgroup/cgroup.controllers is missing." >&2
    exit 2
fi

if [ "${LT_V2_TEST_ALLOW_RUNNING_HUB:-0}" != "1" ]; then
    if pgrep -x local-taskerhub >/dev/null 2>&1 || \
       pgrep -x local-taskerhub-debug >/dev/null 2>&1; then
        echo "A local-tasker hub is already running; stop it before this test" >&2
        echo "(or set LT_V2_TEST_ALLOW_RUNNING_HUB=1 if you accept cgroup scan overlap)." >&2
        exit 2
    fi
fi

PASS=0
FAIL=0
ok()  { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad() { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
hdr() { printf '\n=== %s ===\n' "$1"; }
proc_cpu_ticks() { awk '{print $14+$15}' "/proc/$1/stat" 2>/dev/null; }

OUT_BASE=${LT_V2_TEST_OUTDIR:-$(pwd)}
OWNER_UID=${SUDO_UID:-$(stat -c %u "$REPO")}
OWNER_GID=${SUDO_GID:-$(stat -c %g "$REPO")}
WORK=$(mktemp -d "$OUT_BASE/lt-v2-root-selftest.XXXXXX")
BIN="$WORK/bin"
RUN="$WORK/run"
CFG="$RUN/config.ini"
SOCK="$RUN/socket.root"
DB="$RUN/lt.db"
LOG="$RUN/server.log"
HUB_PID=
JOB_IDS=""

hand_back_artifacts() {
    [ -e "$WORK" ] || return 0
    # Hand kept artifacts back to the invoking user so they need no sudo to
    # inspect or delete them later.
    chown -R "$OWNER_UID:$OWNER_GID" "$WORK" 2>/dev/null || true
    chmod -R u+rwX,go+rX "$WORK" 2>/dev/null || true
}

cleanup() {
    if [ -n "$HUB_PID" ]; then
        kill "$HUB_PID" 2>/dev/null
        wait "$HUB_PID" 2>/dev/null
    fi
    # Stop leftover test jobs through the client if it can still talk.
    if [ -S "$SOCK" ] && [ -x "$BIN/local-tasker" ]; then
        for j in $JOB_IDS; do
            LT_SOCKET="$SOCK" "$BIN/local-tasker" -k "$j" >/dev/null 2>&1 || true
        done
    fi
    # Kill any leftover test helper processes identified by our temp path.
    pkill -KILL -f "$RUN/ltmpicleaner" 2>/dev/null || true
    # Make the artifacts readable/removable by the invoking (non-root) user too.
    if [ "${KEEP:-1}" = "1" ]; then
        hand_back_artifacts
        echo "artifacts kept in $WORK"
    else
        rm -rf "$WORK"
    fi
}
trap cleanup EXIT INT TERM

mkdir -p "$BIN" "$RUN"
chmod 755 "$WORK" "$BIN" "$RUN"
# Also keep a full transcript of the test next to the server artifacts.
exec > >(tee "$WORK/root-selftest.log") 2>&1

hdr "build private v2 + binding + PID Cleaner binaries"
if [ ! -f "$REPO/topology.h" ]; then
    echo "topology.h missing; run ./make.py and confirm a CPU-binding mode first." >&2
    exit 2
fi
if ! make OBJDIR="$WORK/obj" CGROUP_V2=1 LT_CPU_BIND=1 PID_CLEANER=1 \
     CC="cc -DPIDCLEAN_SCAN_INTERVAL_SEC=2" \
     CLIENT="$BIN/local-tasker" SERVER="$BIN/local-taskerhub" >"$WORK/build.log" 2>&1; then
    echo "build failed; see $WORK/build.log" >&2
    tail -30 "$WORK/build.log" >&2
    exit 2
fi
"$BIN/local-tasker" -V | grep -q 'cgroups v2, cpu-bind on' \
    && ok "built cgroups v2 + cpu-bind on release" \
    || { bad "unexpected build variant"; exit 2; }
strings "$BIN/local-taskerhub" | grep -q 'MPI PID Cleaner started' \
    && ok "PID Cleaner compiled in" || bad "PID Cleaner missing from build"

# A copy with a unique process name/path for deterministic pgrep matching.
cp /bin/sleep "$RUN/ltmpicleaner"
chmod 755 "$RUN/ltmpicleaner"
mkdir -p "$RUN/other"
cp /bin/sleep "$RUN/other/ltmpicleaner"
chmod 755 "$RUN/other/ltmpicleaner"

FIRST_JOBID=$(( 5000000 + ($$ % 1000000) ))
cat > "$CFG" <<EOF
[global]
LT_SERVICE_NAME = v2root
LT_SLOTS = 2
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = $FIRST_JOBID
LT_LOGFILE_PATH = $RUN/lt_log.txt
LT_SQLITE_PATH = $DB
LT_MAXFINISHED = 100
LT_MAXCONN = 64
LT_RSS_INTERVAL = 5

[user:root]
slots = 2
max_wall_time = 604800

[pidclean.mpi]
select = "ltmpicleaner"
timeout = 2
group = root
path =
    $RUN/ltmpicleaner
EOF

export LT_SOCKET="$SOCK"
cd "$RUN" || exit 2

start_server() {
    : > "$LOG"
    "$BIN/local-taskerhub" --daemon --config "$CFG" >>"$LOG" 2>&1 &
    HUB_PID=$!
    for _ in $(seq 1 120); do
        "$BIN/local-tasker" -l >/dev/null 2>&1 && return 0
        sleep 0.05
    done
    return 1
}
stop_server_sigkill() {
    kill -9 "$HUB_PID" 2>/dev/null
    wait "$HUB_PID" 2>/dev/null
    HUB_PID=
    sleep 0.2
}

hdr "server startup on real cgroups v2"
start_server && ok "v2 hub started" || { bad "hub did not start"; tail -40 "$LOG"; exit 2; }
grep -q "cgroups=v2 cpu-bind=on" "$SOCK.error" 2>/dev/null \
    && ok "diagnostic banner reports v2/bind" || bad "banner variant missing"
grep -q "MPI PID Cleaner started" "$LOG" \
    && ok "MPI PID Cleaner thread started" || bad "PID Cleaner not started"
[ -r /sys/fs/cgroup/cgroup.subtree_control ] && \
    grep -q 'cpu' /sys/fs/cgroup/cgroup.subtree_control \
    && ok "cpu controller enabled in root subtree_control" \
    || bad "cpu controller not enabled in root subtree_control"

hdr "job, v2 quota, cpuset, PID acquisition"
# CPU-burning command so pause can be verified by frozen CPU time, not by the
# misleading /proc state (a cgroup-v2 frozen sleeping task can still show 'S').
JOB=$( "$BIN/local-tasker" -N 1 bash -c 'while :; do :; done' 2>&1 \
        | sed -n 's/^New JobID: //p' | head -1 )
[ -n "$JOB" ] && { ok "job $JOB submitted"; JOB_IDS="$JOB_IDS $JOB"; } \
    || { bad "submit failed"; exit 2; }
sleep 1
STATE=$("$BIN/local-tasker" -s "$JOB" 2>/dev/null | tr -d '\r\n')
[ "$STATE" = "running" ] && ok "job state running" || bad "job state '$STATE'"

INFO=$("$BIN/local-tasker" -i "$JOB" 2>&1)
JPID=$(printf '%s\n' "$INFO" | sed -n 's/.*PID: \([0-9]*\).*/\1/p' | head -1)
[ -n "$JPID" ] && [ -d "/proc/$JPID" ] \
    && ok "-i shows live job PID $JPID" || bad "-i PID missing/dead ('$JPID')"
CPID=$(awk '{print $1}' "/proc/$JPID/task/$JPID/children" 2>/dev/null)
[ -n "$CPID" ] && [ -d "/proc/$CPID" ] \
    && ok "command child PID $CPID acquired" || bad "cannot find command child PID"

FJ=$("$BIN/local-tasker" --find-by-pid "$CPID" 2>/dev/null | tr -d '\r\n')
[ "$FJ" = "$JOB" ] && ok "--find-by-pid $CPID -> job $JOB" \
    || bad "--find-by-pid returned '$FJ' (want $JOB)"
JSON=$("$BIN/local-tasker" -M json -J "$JOB" 2>/dev/null)
echo "$JSON" | grep -q "\"pid\":$JPID" && ok "JSON -J reports PID $JPID" \
    || bad "JSON PID mismatch"

CG="/sys/fs/cgroup/LOCALTASKER_${JOB}_${JPID}"
[ -d "$CG" ] && ok "real v2 job cgroup $(basename "$CG") exists" \
    || { bad "cgroup directory missing"; exit 2; }
Q=$(cat "$CG/cpu.max" 2>/dev/null)
[ "$Q" = "100000 100000" ] && ok "v2 cpu.max = 100000 100000 (1 slot)" \
    || bad "cpu.max wrong: '$Q'"
grep -qx "$JPID" "$CG/cgroup.procs" && ok "job PID in cgroup.procs" \
    || bad "job PID missing from cgroup.procs"
grep -qx "$CPID" "$CG/cgroup.procs" && ok "command PID in cgroup.procs (v2 membership)" \
    || bad "command PID missing from cgroup.procs"
CPUS=$(cat "$CG/cpuset.cpus" 2>/dev/null)
[ -n "$CPUS" ] && ok "v2 cpuset.cpus set by CPU binding ($CPUS)" \
    || bad "cpuset.cpus is empty"
MEMS=$(cat "$CG/cpuset.mems" 2>/dev/null)
[ -n "$MEMS" ] && ok "v2 cpuset.mems set by CPU binding ($MEMS)" \
    || bad "cpuset.mems is empty"

hdr "pause / resume via cgroup.freeze"
"$BIN/local-tasker" --pause "$JOB" >/dev/null 2>&1
for _ in $(seq 1 60); do
    grep -q 'frozen 1' "$CG/cgroup.events" 2>/dev/null && break
    sleep 0.05
done
STATE=$("$BIN/local-tasker" -s "$JOB" 2>/dev/null | tr -d '\r\n')
[ "$STATE" = "pause" ] && ok "state is pause" || bad "state after pause '$STATE'"
grep -q 'frozen 1' "$CG/cgroup.events" && ok "cgroup.events reports frozen=1" \
    || bad "cgroup.events not frozen: $(cat "$CG/cgroup.events" 2>/dev/null)"
[ "$(cat "$CG/cgroup.freeze" 2>/dev/null)" = "1" ] \
    && ok "cgroup.freeze = 1" || bad "cgroup.freeze not 1"
# Verify the kernel really stopped the busy command: CPU time must not advance.
sleep 0.2
TICKS_BEFORE=$(proc_cpu_ticks "$CPID")
sleep 1
TICKS_FROZEN=$(proc_cpu_ticks "$CPID")
[ -n "$TICKS_BEFORE" ] && [ "$TICKS_FROZEN" = "$TICKS_BEFORE" ] \
    && ok "command CPU time frozen ($TICKS_FROZEN ticks)" \
    || bad "command CPU time advanced while paused ($TICKS_BEFORE -> $TICKS_FROZEN)"

"$BIN/local-tasker" --cont "$JOB" >/dev/null 2>&1
for _ in $(seq 1 60); do
    grep -q 'frozen 0' "$CG/cgroup.events" 2>/dev/null && break
    sleep 0.05
done
STATE=$("$BIN/local-tasker" -s "$JOB" 2>/dev/null | tr -d '\r\n')
[ "$STATE" = "running" ] && ok "state is running after --cont" \
    || bad "state after cont '$STATE'"
grep -q 'frozen 0' "$CG/cgroup.events" && ok "cgroup.events reports frozen=0" \
    || bad "cgroup.events not thawed"
[ "$(cat "$CG/cgroup.freeze" 2>/dev/null)" = "0" ] \
    && ok "cgroup.freeze = 0" || bad "cgroup.freeze not 0"
sleep 0.2
sleep 1
TICKS_RESUMED=$(proc_cpu_ticks "$CPID")
[ -n "$TICKS_RESUMED" ] && [ "$TICKS_RESUMED" -gt "$TICKS_FROZEN" ] \
    && ok "command CPU time advances after resume ($TICKS_FROZEN -> $TICKS_RESUMED)" \
    || bad "command CPU time did not advance after resume ($TICKS_FROZEN -> $TICKS_RESUMED)"

hdr "paused job across server crash/restart"
"$BIN/local-tasker" --pause "$JOB" >/dev/null 2>&1
sleep 0.3
stop_server_sigkill
[ -d "/proc/$CPID" ] && ok "paused job process survives server SIGKILL" \
    || bad "job process died with server"
grep -q 'frozen 1' "$CG/cgroup.events" \
    && ok "cgroup stays frozen while server is down" \
    || bad "cgroup thawed while server down"
start_server && ok "v2 hub restarted" \
    || { bad "restart failed"; tail -40 "$LOG"; exit 2; }
# Wait for the client to reconnect (5s retry interval) and server restore.
for _ in $(seq 1 120); do
    STATE=$("$BIN/local-tasker" -s "$JOB" 2>/dev/null | tr -d '\r\n')
    [ "$STATE" = "pause" ] && break
    sleep 0.1
done
[ "$STATE" = "pause" ] && ok "paused job restored as pause from SQLite" \
    || bad "restored state '$STATE'"
grep -q 'frozen 1' "$CG/cgroup.events" \
    && ok "cgroup still frozen after restart" || bad "cgroup not frozen after restart"
"$BIN/local-tasker" --cont "$JOB" >/dev/null 2>&1
for _ in $(seq 1 120); do
    grep -q 'frozen 0' "$CG/cgroup.events" 2>/dev/null && break
    sleep 0.05
done
STATE=$("$BIN/local-tasker" -s "$JOB" 2>/dev/null | tr -d '\r\n')
[ "$STATE" = "running" ] && ok "restored paused job resumes after --cont" \
    || bad "post-restart cont state '$STATE'"
"$BIN/local-tasker" -k "$JOB" >/dev/null 2>&1
for _ in $(seq 1 100); do
    STATE=$("$BIN/local-tasker" -s "$JOB" 2>/dev/null | tr -d '\r\n')
    case "$STATE" in
        running|pause) sleep 0.1 ;;
        *) break ;;
    esac
done
case "$STATE" in
    running|pause) bad "kill failed (state '$STATE')" ;;
    *) ok "killed job left active state ($STATE)" ;;
esac
for _ in $(seq 1 100); do
    [ ! -d "$CG" ] && break
    sleep 0.05
done
[ ! -d "$CG" ] && ok "real v2 job cgroup removed after cleanup" \
    || bad "cgroup left behind after cleanup"

hdr "running job across server crash/restart"
JOB2=$( "$BIN/local-tasker" "$RUN/ltmpicleaner" 12 2>&1 \
        | sed -n 's/^New JobID: //p' | head -1 )
[ -n "$JOB2" ] && JOB_IDS="$JOB_IDS $JOB2" || bad "second job submit failed"
sleep 1
STATE=$("$BIN/local-tasker" -s "$JOB2" 2>/dev/null | tr -d '\r\n')
[ "$STATE" = "running" ] && ok "job $JOB2 running" || bad "job state '$STATE'"
JPID2=$( "$BIN/local-tasker" -i "$JOB2" 2>&1 \
          | sed -n 's/.*PID: \([0-9]*\).*/\1/p' | head -1 )
CG2="/sys/fs/cgroup/LOCALTASKER_${JOB2}_${JPID2}"
stop_server_sigkill
[ -d "/proc/$JPID2" ] && ok "running job process survives server SIGKILL" \
    || bad "running job died with server"
[ -d "$CG2" ] && ok "v2 cgroup survives server SIGKILL" || bad "cgroup vanished"
start_server && ok "v2 hub restarted again" \
    || { bad "second restart failed"; tail -40 "$LOG"; exit 2; }
for _ in $(seq 1 120); do
    STATE=$("$BIN/local-tasker" -s "$JOB2" 2>/dev/null | tr -d '\r\n')
    [ "$STATE" = "running" ] && break
    sleep 0.1
done
[ "$STATE" = "running" ] && ok "running job restored and client reconnected" \
    || bad "running job recovery state '$STATE'"
for _ in $(seq 1 250); do
    STATE=$("$BIN/local-tasker" -s "$JOB2" 2>/dev/null | tr -d '\r\n')
    [ "$STATE" = "finished" ] && break
    sleep 0.1
done
[ "$STATE" = "finished" ] && ok "reconnected running job finished normally" \
    || bad "reconnected job state '$STATE'"
for _ in $(seq 1 100); do
    [ ! -d "$CG2" ] && break
    sleep 0.05
done
[ ! -d "$CG2" ] && ok "v2 cgroup removed after restored job finished" \
    || bad "restored job cgroup left behind"

hdr "MPI PID Cleaner on real cgroups v2"
"$RUN/ltmpicleaner" 30 &
UNOWNED=$!
"$RUN/other/ltmpicleaner" 30 &
WRONGPATH=$!
JOBP=$( "$BIN/local-tasker" "$RUN/ltmpicleaner" 30 2>&1 \
        | sed -n 's/^New JobID: //p' | head -1 )
[ -n "$JOBP" ] && { JOB_IDS="$JOB_IDS $JOBP"; ok "managed cleaner-test job $JOBP submitted"; } \
    || bad "managed job submit failed"
sleep 1
STATE=$("$BIN/local-tasker" -s "$JOBP" 2>/dev/null | tr -d '\r\n')
[ "$STATE" = "running" ] && ok "managed job running before scans" \
    || bad "managed job state '$STATE'"
kill -0 "$UNOWNED" 2>/dev/null && ok "unowned process started (pid $UNOWNED)" \
    || bad "unowned process not running"
kill -0 "$WRONGPATH" 2>/dev/null && ok "non-whitelisted path process started" \
    || bad "wrong-path process not running"
# scan interval 2s + timeout 2s: allow up to 15s.
for _ in $(seq 1 150); do
    kill -0 "$UNOWNED" 2>/dev/null || break
    sleep 0.1
done
if kill -0 "$UNOWNED" 2>/dev/null; then
    bad "unowned MPI-like process was NOT cleaned (pid $UNOWNED)"
else
    ok "unowned MPI-like process cleaned by PID Cleaner"
fi
STATE=$("$BIN/local-tasker" -s "$JOBP" 2>/dev/null | tr -d '\r\n')
[ "$STATE" = "running" ] && ok "managed job survives PID Cleaner (state=$STATE)" \
    || bad "managed job was affected (state '$STATE')"
kill -0 "$WRONGPATH" 2>/dev/null && ok "non-whitelisted path process ignored" \
    || bad "non-whitelisted path process was killed"
grep -q "\[pidclean\] tracking unowned pid $UNOWNED" "$LOG" \
    && ok "pidclean log: tracked unowned pid $UNOWNED" \
    || bad "pidclean log missing tracking entry"
grep -q "\[pidclean\] pid .* belongs to job $JOBP" "$LOG" \
    && ok "pidclean log: managed pid recognized as job $JOBP" \
    || bad "pidclean log missing managed ownership entry"
grep -q "\[pidclean\] pid $UNOWNED unowned for" "$LOG" \
    && ok "pidclean log: timeout cleanup for $UNOWNED" \
    || bad "pidclean log missing cleanup entry"

"$BIN/local-tasker" -k "$JOBP" >/dev/null 2>&1
kill -KILL "$WRONGPATH" 2>/dev/null
sleep 0.5

hdr "result"
echo "  pass=$PASS fail=$FAIL"
[ "$FAIL" -eq 0 ]
