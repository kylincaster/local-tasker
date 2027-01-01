#!/bin/bash
# Root end-to-end GPU selftest for LocalTasker.
#
# Run with sudo:
#   sudo ./tools/gpu-root-selftest.sh
#   KEEP=0 sudo ./tools/gpu-root-selftest.sh   # remove temp artifacts
#
# What it covers:
#   - builds a private release GPU binary set (GPU=1, auto-detects cgroups
#     v1 vs v2 from /sys/fs/cgroup; v1 exercises the devices controller)
#   - compiles tools/gpu_probe.c (real CUDA driver API via dlopen, no nvcc)
#   - server startup, unified MPS attempt, GPU status/detail display
#   - cgroup GPU device isolation: a pure CPU job cannot open GPU device nodes
#     or initialize CUDA; a GPU job may open its assigned GPU but not another
#     GPU (a synthetic major:minor node is used to prove the per-GPU deny)
#   - an actual CUDA job allocating GPU memory (probe prints CUDA devices and
#     CUDA_MPS_PINNED_DEVICE_MEM_LIMIT); multi-GPU when the host has 2+
#   - multi-process (MPI-like) CUDA job and per-job memory aggregation when
#     nvidia-smi reports numeric compute-app used_memory (on WSL/drivers that
#     report [N/A], the numeric peak assertions are skipped, not failed)
#   - GPU pause keeps the GPU reservation; GPU jobs ignore wall-time auto
#     pause/requeue
#   - SQLite crash recovery: SIGKILL the hub with RUNNING + PAUSED + QUEUED GPU
#     jobs, restart, verify client reconnect, restored GPU accounting, cgroup
#     device policy, DB rows, orphan-row cleanup, and cleanup after finish
#   - over-memory policy (increase/kill) against a real CUDA allocation when
#     nvidia-smi reports numeric used_memory; on WSL it reports [N/A], so that
#     section is reported as skipped (driver limitation, not a test failure)
#
# Cgroups v1 branch: detects the mounted devices controller, builds with
# CGROUP_V2=0 GPU=1, and runs the same end-to-end checks against real kernel
# v1 device-cgroup enforcement: CPU jobs denied /dev/nvidia* and /dev/dxg,
# GPU jobs limited to assigned cards, pause/resume, SIGKILL hub recovery and
# cleanup of devices/LOCALTASKER_<jobid>_<pid>. The implementation writes exact
# devices.deny exceptions (a wildcard deny cannot be carved out with
# devices.allow on v1; see the note in src/gpu_cgroups.c).
# Artifacts are kept by default in ./lt-gpu-root-selftest.XXXXXX.
# Set LT_GPU_TEST_ALLOW_RUNNING_HUB=1 to allow an overlapping hub.
# Exit status: 0 pass, 1 failure, 2 environment/setup error.

set -u
umask 022

REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 2

if [ "$(id -u)" != "0" ]; then
    echo "This test must be run as root: sudo $0" >&2
    exit 2
fi
CGROUP_V2=0
if [ -e /sys/fs/cgroup/cgroup.controllers ]; then
    CGROUP_V2=1
fi
if [ "$CGROUP_V2" = "1" ]; then
    CG_LABEL=v2
else
    CG_LABEL=v1
    if [ ! -d /sys/fs/cgroup/devices ] || [ ! -w /sys/fs/cgroup/devices ]; then
        echo "Not a usable cgroups v1 host: /sys/fs/cgroup/devices missing or not writable." >&2
        exit 2
    fi
    if [ ! -d /sys/fs/cgroup/cpu ] || [ ! -d /sys/fs/cgroup/freezer ]; then
        echo "Cgroups v1 host is missing cpu/freezer controllers." >&2
        exit 2
    fi
fi
CGROUP_V1_CONTROLLERS="cpu freezer devices cpuacct memory cpuset"
# sudo commonly resets PATH via secure_path, which drops /usr/lib/wsl/lib on
# WSL even though that is where nvidia-smi lives. Add known tool directories
# before checking (the server/make.py have their own fallbacks too).
add_nvidia_path() {
    for d in /usr/lib/wsl/lib /usr/local/nvidia/bin /usr/local/cuda/bin; do
        if [ -x "$d/nvidia-smi" ] && ! printf ':%s:' "$PATH" | grep -q ":$d:"; then
            PATH="$d:$PATH"
        fi
    done
    export PATH
}
add_nvidia_path
if ! command -v nvidia-smi >/dev/null 2>&1; then
    for p in /usr/lib/wsl/lib/nvidia-smi /usr/bin/nvidia-smi \
             /usr/local/nvidia/bin/nvidia-smi /usr/local/cuda/bin/nvidia-smi; do
        if [ -x "$p" ]; then
            PATH="$(dirname "$p"):$PATH"
            export PATH
            break
        fi
    done
fi
if ! command -v nvidia-smi >/dev/null 2>&1; then
    echo "nvidia-smi not found: this GPU test needs an NVIDIA environment." >&2
    echo "Checked PATH=$PATH and /usr/lib/wsl/lib/nvidia-smi etc." >&2
    exit 2
fi
echo "nvidia-smi: $(command -v nvidia-smi)"
if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 is required (used for SQLite/JSON checks)." >&2
    exit 2
fi
if [ "${LT_GPU_TEST_ALLOW_RUNNING_HUB:-0}" != "1" ]; then
    if pgrep -x local-taskerhub >/dev/null 2>&1 || \
       pgrep -x local-taskerhub-debug >/dev/null 2>&1; then
        echo "A local-tasker hub is already running; stop it first." >&2
        echo "(or set LT_GPU_TEST_ALLOW_RUNNING_HUB=1 if you accept overlap)" >&2
        exit 2
    fi
fi

PASS=0
FAIL=0
SKIP=0
ok()   { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
skip() { SKIP=$((SKIP+1)); printf '  skip  %s\n' "$1"; }
hdr()  { printf '\n=== %s ===\n' "$1"; }

FIRST_JOBID=$(( 8000000 + ($$ % 900000) ))
OUT_BASE=${LT_GPU_TEST_OUTDIR:-$(pwd)}
OWNER_UID=${SUDO_UID:-$(stat -c %u "$REPO")}
OWNER_GID=${SUDO_GID:-$(stat -c %g "$REPO")}
WORK=$(mktemp -d "$OUT_BASE/lt-gpu-root-selftest.XXXXXX")
BIN="$WORK/bin"
RUN="$WORK/run"
CFG="$RUN/config.ini"
SOCK="$RUN/socket.root"
DB="$RUN/lt.db"
LOG="$RUN/server.log"
PROBE="$BIN/gpu_probe"
HUB_PID=
JOB_IDS=""
BAD_NODE=""
APP_MEM_NUMERIC=0
TOTAL_MIB=$(nvidia-smi --query-gpu=memory.total --format=csv,noheader,nounits | head -1 | tr -d ' ')
GPU_COUNT=$(nvidia-smi --query-gpu=index --format=csv,noheader | grep -c .)

cgroup_base_dirs() {
    if [ "$CGROUP_V2" = "1" ]; then
        echo /sys/fs/cgroup
    else
        local c
        for c in $CGROUP_V1_CONTROLLERS; do
            echo "/sys/fs/cgroup/$c"
        done
    fi
}
job_group_exists() { # $1 jobid
    local j=$1 base d
    for base in $(cgroup_base_dirs); do
        for d in "$base/LOCALTASKER_${j}_"*; do
            [ -d "$d" ] && return 0
        done
    done
    return 1
}

hand_back_artifacts() {
    [ -e "$WORK" ] || return 0
    # Hand kept artifacts back to the invoking user so they need no sudo to
    # inspect or delete them later.
    chown -R "$OWNER_UID:$OWNER_GID" "$WORK" 2>/dev/null || true
    chmod -R u+rwX,go+rX "$WORK" 2>/dev/null || true
}

cleanup() {
    if [ -n "$HUB_PID" ] && kill -0 "$HUB_PID" 2>/dev/null; then
        for j in $JOB_IDS; do
            [ -S "$SOCK" ] && LT_SOCKET="$SOCK" "$BIN/local-tasker" -k "$j" \
                >/dev/null 2>&1 || true
        done
        sleep 0.2
        kill -TERM "$HUB_PID" 2>/dev/null || true
        wait "$HUB_PID" 2>/dev/null || true
    fi
    pkill -KILL -f "$RUN/" 2>/dev/null || true
    pkill -KILL -f "$BIN/local-tasker " 2>/dev/null || true
    # Remove test job cgroups (tracked by the submitted job IDs) left after a
    # hard-killed hub. Never touch cgroups of jobs this test did not create.
    for j in $JOB_IDS; do
        for base in $(cgroup_base_dirs); do
            for d in "$base/LOCALTASKER_${j}_"*; do
                [ -d "$d" ] || continue
                for _ in $(seq 1 20); do
                    [ -s "$d/cgroup.procs" ] || break
                    for p in $(cat "$d/cgroup.procs" 2>/dev/null); do
                        kill -KILL "$p" 2>/dev/null || true
                    done
                    sleep 0.05
                done
                rmdir "$d" 2>/dev/null || true
            done
        done
    done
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
exec > >(tee "$WORK/gpu-root-selftest.log") 2>&1

db_query() {
    python3 - "$DB" "$1" <<'PY'
import sqlite3, sys
db, q = sys.argv[1], sys.argv[2]
c = sqlite3.connect(db, timeout=5)
try:
    r = c.execute(q).fetchall()
    for row in r:
        print("|".join("" if v is None else str(v) for v in row))
finally:
    c.close()
PY
}

hdr "build private release GPU binaries + CUDA probe"
if ! make OBJDIR="$WORK/obj" GPU=1 CGROUP_V2="$CGROUP_V2" DEBUG=0 \
     LT_CPU_BIND=0 PID_CLEANER=0 \
     CLIENT="$BIN/local-tasker" SERVER="$BIN/local-taskerhub" \
     >"$WORK/build.log" 2>&1; then
    bad "private GPU build failed"
    tail -40 "$WORK/build.log"
    exit 2
fi
if "$BIN/local-tasker" -V | grep -q "cgroups $CG_LABEL, cpu-bind off, gpu on, release"; then
    ok "built GPU release binaries: $("$BIN/local-tasker" -V | sed -n '2p')"
else
    bad "binary variant wrong: $("$BIN/local-tasker" -V | head -2)"
    exit 2
fi
if ! cc -std=gnu11 -Wall -O2 -o "$PROBE" tools/gpu_probe.c -ldl \
     >"$WORK/probe-build.log" 2>&1; then
    bad "gpu_probe.c failed to compile"
    cat "$WORK/probe-build.log"
    exit 2
fi
ok "compiled tools/gpu_probe.c (real CUDA driver probe)"
"$PROBE" open /dev/null >/dev/null 2>&1

[ "$GPU_COUNT" -ge 1 ] && ok "nvidia-smi reports $GPU_COUNT GPU(s)" \
    || { bad "no GPU reported"; exit 2; }
echo "       GPU 0 total memory: ${TOTAL_MIB} MiB"

# A synthetic node on the NVIDIA character major (195) with an unassigned
# minor lets us prove that a GPU job assigned GPU 0 cannot open another GPU.
# The cgroup device filter matches major:minor, not the path name.
if mknod "$RUN/nvidia-other" c 195 1 2>/dev/null; then
    BAD_NODE="$RUN/nvidia-other"
    ok "created synthetic other-GPU device node (195:1)"
else
    skip "mknod c 195:1 unavailable; cannot create synthetic other-GPU node"
fi

FIRST_JOBID=$(( 8000000 + ($$ % 900000) ))
cat > "$CFG" <<EOF
[global]
LT_SERVICE_NAME = gpu_root
LT_SLOTS = 4
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = $FIRST_JOBID
LT_LOGFILE_PATH = $RUN/lt_log.txt
LT_SQLITE_PATH = $DB
LT_MAXFINISHED = 100
LT_MAXCONN = 64
LT_RSS_INTERVAL = 1

[GPU.config]
GPU_MEMORY_POLICY = increase
GPU_MONITOR_INTERVAL = 1

[user:root]
slots = 4
max_wall_time = 604800
EOF

export LT_SOCKET="$SOCK"
C="$BIN/local-tasker"
cd "$RUN" || exit 2

start_server() {
    : > "$LOG"
    "$BIN/local-taskerhub" --daemon --config "$CFG" >>"$LOG" 2>&1 &
    HUB_PID=$!
    for _ in $(seq 1 120); do
        "$C" -l >/dev/null 2>&1 && return 0
        sleep 0.05
    done
    return 1
}
stop_server_sigkill() {
    kill -9 "$HUB_PID" 2>/dev/null
    wait "$HUB_PID" 2>/dev/null || true
    HUB_PID=
    sleep 0.2
}
wait_job_state() { # $1 job, $2 wanted ERE, $3 tries
    local j=$1 want=$2 tries=${3:-100} st=""
    for _ in $(seq 1 "$tries"); do
        st=$("$C" -s "$j" 2>/dev/null | tr -d '\r\n')
        if [[ "$st" =~ $want ]]; then
            echo "$st"
            return 0
        fi
        sleep 0.1
    done
    echo "$st"
    return 1
}
job_pid_and_cg() { # $1 job -> echo "pid cgdir" (devices dir on v1)
    local j=$1 info jp
    info=$("$C" -i "$j" 2>&1)
    jp=$(printf '%s\n' "$info" | sed -n 's/.*PID: \([0-9]*\).*/\1/p' | head -1)
    if [ "$CGROUP_V2" = "1" ]; then
        printf '%s /sys/fs/cgroup/LOCALTASKER_%s_%s' "$jp" "$j" "$jp"
    else
        printf '%s /sys/fs/cgroup/devices/LOCALTASKER_%s_%s' "$jp" "$j" "$jp"
    fi
}
json_field() { # $1 job $2 python expr on dict d
    "$C" -M json -J "$1" 2>/dev/null | python3 -c '
import json,sys
data=json.load(sys.stdin)
d=data[0] if isinstance(data,list) and data else {}
print(eval(sys.argv[1], {"d": d}))
' "$2"
}
compute_app_mem_numeric() { # true if nvidia-smi reports per-process used_memory
    local apps
    apps=$(nvidia-smi --query-compute-apps=pid,gpu_bus_id,used_memory \
               --format=csv,noheader,nounits 2>/dev/null || true)
    printf '%s\n' "$apps" | \
        grep -qE '^[[:space:]]*[0-9]+,[^,]*,[[:space:]]*[0-9]+'
}

hdr "server startup, GPU display and MPS"
start_server && ok "GPU release hub started" \
    || { bad "hub did not start"; tail -40 "$LOG"; tail -20 "$SOCK.error" 2>/dev/null; exit 2; }
grep -q 'gpu=on' "$SOCK.error" 2>/dev/null \
    && ok "diagnostic banner reports gpu=on" || bad "gpu=on missing from banner"
grep -q "cgroups=$CG_LABEL" "$SOCK.error" 2>/dev/null \
    && ok "diagnostic banner reports cgroups=$CG_LABEL" \
    || bad "cgroups=$CG_LABEL missing from banner"
LIST=$("$C" -l --gpu-detail 2>&1)
echo "$LIST" | grep -q 'GPU: \[' \
    && ok "list header shows GPU status percentages" || bad "GPU status missing: $LIST"
echo "$LIST" | grep -q '^GPU 0:' \
    && ok "list --gpu-detail shows per-GPU line" || bad "GPU detail missing"
if grep -q 'nvidia-cuda-mps-control not found' "$SOCK.error" "$LOG" 2>/dev/null; then
    skip "nvidia-cuda-mps-control missing on this host; unified MPS unavailable"
else
    ok "shared LocalTasker MPS service ensured"
    for _ in $(seq 1 50); do
        [ -S /tmp/localtasker-mps/control ] && break
        sleep 0.1
    done
fi

hdr "cgroup device isolation: pure CPU job cannot use any GPU"
CPU_OUT="$RUN/cpu_access.out"
CPU_SCRIPT="$RUN/cpu_test.sh"
DEV_PATHS=""
[ -c /dev/dxg ] && DEV_PATHS="$DEV_PATHS /dev/dxg"
for p in /dev/nvidia[0-9]* /dev/nvidiactl /dev/nvidia-uvm \
         /dev/nvidia-uvm-tools /dev/nvidia-modeset; do
    [ -c "$p" ] && DEV_PATHS="$DEV_PATHS $p"
done
for p in /dev/nvidia-caps/*; do
    [ -c "$p" ] && DEV_PATHS="$DEV_PATHS $p"
done
[ -n "$BAD_NODE" ] && DEV_PATHS="$DEV_PATHS $BAD_NODE"
cat > "$CPU_SCRIPT" <<EOF
#!/bin/sh
PROBE="$PROBE"
OUT="$CPU_OUT"
: > "\$OUT"
for p in $DEV_PATHS; do
    msg=\$("\$PROBE" open "\$p" 2>&1)
    rc=\$?
    echo "\$msg rc=\$rc" >> "\$OUT"
done
"\$PROBE" cuda 0 0 >> "\$OUT" 2>&1
echo "cuda_rc=\$?" >> "\$OUT"
EOF
chmod 755 "$CPU_SCRIPT"
if [ -z "$DEV_PATHS" ]; then
    skip "no GPU device nodes found to probe"
else
    CJOB=$("$C" -N 1 "$CPU_SCRIPT" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
    if [ -n "$CJOB" ]; then
        JOB_IDS="$JOB_IDS $CJOB"
        ok "CPU-only probe job $CJOB submitted"
        wait_job_state "$CJOB" '^(finished|failed)' 120 >/dev/null || true
        if grep -q 'ALLOWED' "$CPU_OUT"; then
            bad "pure CPU job opened a GPU device node: $(cat "$CPU_OUT")"
        else
            ok "pure CPU job denied all GPU device nodes"
        fi
        grep -q '^cuda_rc=[1-9]' "$CPU_OUT" \
            && ok "pure CPU job could not initialize CUDA (cgroup denied)" \
            || bad "pure CPU job initialized CUDA despite no -g: $(cat "$CPU_OUT")"
    else
        bad "CPU probe job submission failed"
    fi
fi

hdr "actual CUDA GPU job + cgroup per-GPU restriction"
GPU_OUT="$RUN/gpu_access.out"
GPU_SCRIPT="$RUN/gpu_test.sh"
ALLOW_PATHS=""
[ -c /dev/dxg ] && ALLOW_PATHS="$ALLOW_PATHS /dev/dxg"
[ -c /dev/nvidia0 ] && ALLOW_PATHS="$ALLOW_PATHS /dev/nvidia0"
cat > "$GPU_SCRIPT" <<EOF
#!/bin/sh
PROBE="$PROBE"
OUT="$GPU_OUT"
: > "\$OUT"
for p in $ALLOW_PATHS; do
    msg=\$("\$PROBE" open "\$p" 2>&1)
    rc=\$?
    echo "ALLOWED_PATH \$msg rc=\$rc" >> "\$OUT"
done
if [ -n "$BAD_NODE" ] && [ -e "$BAD_NODE" ]; then
    msg=\$("\$PROBE" open "$BAD_NODE" 2>&1)
    rc=\$?
    echo "OTHER_GPU \$msg rc=\$rc" >> "\$OUT"
fi
"\$PROBE" cuda "\$1" "\$2" >> "\$OUT" 2>&1
echo "cuda_rc=\$?" >> "\$OUT"
EOF
chmod 755 "$GPU_SCRIPT"
GJOB=$("$C" -g "0=512M" "$GPU_SCRIPT" 64 5 2>&1 | sed -n 's/^New JobID: //p' | head -1)
if [ -z "$GJOB" ]; then
    bad "GPU job submission failed"
else
    JOB_IDS="$JOB_IDS $GJOB"
    ok "GPU job $GJOB submitted with -g 0=512M"
    sleep 1.2
    STATE=$("$C" -s "$GJOB" 2>/dev/null | tr -d '\r\n')
    [ "$STATE" = "running" ] && ok "GPU job running" || bad "GPU job state '$STATE'"
    json_field "$GJOB" 'd.get("gpu_ids")' | grep -q '\[0\]' \
        && ok "JSON reports assigned GPU 0" || bad "JSON gpu_ids wrong"
    json_field "$GJOB" 'd.get("gpu_req_mb")' | grep -q '512' \
        && ok "JSON reports requested 512 MiB" || bad "JSON gpu_req_mb wrong"
    LIST=$("$C" -l 2>&1 | head -1)
    echo "$LIST" | grep -q 'GPU: \[[1-9]' \
        && ok "list GPU usage increased while CUDA job runs ($LIST)" \
        || bad "list GPU usage did not increase: $LIST"
    if compute_app_mem_numeric; then
        APP_MEM_NUMERIC=1
    fi
    read -r JPID CG <<<"$(job_pid_and_cg "$GJOB")"
    [ -d "$CG" ] && ok "job cgroup exists: $(basename "$CG")" \
        || bad "job cgroup missing: $CG"
    [ -n "$JPID" ] && grep -qx "$JPID" "$CG/cgroup.procs" 2>/dev/null \
        && ok "job PID $JPID is in cgroup.procs" || bad "PID not in cgroup"
    wait_job_state "$GJOB" '^(finished|failed)' 150 >/dev/null || bad "GPU job did not finish"
    if grep -q '^CUDA_OK devices=1' "$GPU_OUT" && \
       grep -q 'CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=0=512M' "$GPU_OUT"; then
        ok "actual CUDA allocation succeeded on assigned GPU (64 MiB in 512M limit)"
    else
        bad "CUDA GPU test failed: $(cat "$GPU_OUT")"
    fi
    if grep -q '^ALLOWED_PATH .*rc=0' "$GPU_OUT"; then
        ok "GPU job can open its GPU device node/dxg"
    else
        bad "GPU job could not open allowed GPU node: $(grep ALLOWED_PATH "$GPU_OUT")"
    fi
    if [ -n "$BAD_NODE" ]; then
        if grep -q '^OTHER_GPU .*rc=2' "$GPU_OUT"; then
            ok "GPU job denied synthetic other-GPU node (195:1)"
        else
            bad "GPU job was not denied other-GPU node: $(grep OTHER_GPU "$GPU_OUT")"
        fi
    fi
fi

hdr "multi-process (MPI-like) GPU job: per-job memory aggregation"
SINGLE_MB=$(json_field "$GJOB" 'd.get("gpu_max_mb",[0])[0]')
if [ "$APP_MEM_NUMERIC" = "1" ]; then
    python3 - "$SINGLE_MB" <<'PY' && ok "single-process GPU job records actual peak gpu_max_mb=$SINGLE_MB MiB" \
        || bad "single-process gpu_max_mb missing/zero: '$SINGLE_MB'"
import sys
sys.exit(0 if float(sys.argv[1]) > 1 else 1)
PY
else
    skip "single-process gpu_max_mb peak skipped: nvidia-smi compute-app used_memory is not numeric on this driver ([N/A])"
fi
MP_OUT="$RUN/mp_gpu.out"
MP_SCRIPT="$RUN/mp_gpu_test.sh"
cat > "$MP_SCRIPT" <<EOF
#!/bin/sh
"$PROBE" cuda 64 5 > "$MP_OUT.1" 2>&1 &
P1=\$!
"$PROBE" cuda 64 5 > "$MP_OUT.2" 2>&1 &
P2=\$!
wait "\$P1"; R1=\$?
wait "\$P2"; R2=\$?
echo "rc1=\$R1 rc2=\$R2" > "$MP_OUT"
cat "$MP_OUT.1" >> "$MP_OUT"
cat "$MP_OUT.2" >> "$MP_OUT"
EOF
chmod 755 "$MP_SCRIPT"
MJOB=$("$C" -g "0=1G" "$MP_SCRIPT" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
if [ -n "$MJOB" ]; then
    JOB_IDS="$JOB_IDS $MJOB"
    ok "multi-process GPU job $MJOB submitted (-g 0=1G)"
    wait_job_state "$MJOB" '^running' 80 >/dev/null || bad "multi-process GPU job did not start"
    sleep 1.5
    read -r MPID MCG <<<"$(job_pid_and_cg "$MJOB")"
    [ -n "$MPID" ] && [ -d "$MCG" ] && grep -qx "$MPID" "$MCG/cgroup.procs" 2>/dev/null \
        && ok "multi-process job cgroup exists with job PID $MPID" \
        || bad "multi-process job cgroup/PID missing: $MCG"
    wait_job_state "$MJOB" '^(finished|failed)' 200 >/dev/null || bad "multi-process GPU job did not finish"
    if [ "$(grep -c '^CUDA_OK devices=1' "$MP_OUT")" = "2" ] && \
       [ "$(grep -c 'CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=0=1G' "$MP_OUT")" = "2" ]; then
        ok "both GPU processes in one job initialized CUDA concurrently"
    else
        bad "multi-process CUDA output wrong: $(cat "$MP_OUT")"
    fi
    MPEAK=$(json_field "$MJOB" 'd.get("gpu_max_mb",[0])[0]')
    if [ "$APP_MEM_NUMERIC" = "1" ]; then
        if python3 - "$SINGLE_MB" "$MPEAK" <<'PY' >"$RUN/mpcheck.out" 2>&1
import sys
single, multi = float(sys.argv[1]), float(sys.argv[2])
assert single > 1, "single-process baseline missing"
ratio = multi / single
if not (1.5 <= ratio <= 2.5):
    raise AssertionError("ratio %.2f (single=%.1f MiB multi=%.1f MiB)"
                         % (ratio, single, multi))
print("OK")
PY
        then
            ok "multi-process job peak is the SUM of both process usages (single=$SINGLE_MB MiB, multi=$MPEAK MiB)"
        else
            bad "multi-process GPU memory aggregation wrong: $(cat "$RUN/mpcheck.out")"
        fi
    else
        skip "multi-process GPU memory aggregation skipped: nvidia-smi compute-app used_memory is not numeric on this driver ([N/A]); single=$SINGLE_MB MiB multi=$MPEAK MiB"
    fi
    [ "$(json_field "$MJOB" 'd.get("gpu_over")')" = "False" ] \
        && ok "multi-process job stays under its 1G request (gpu_over=false)" \
        || bad "multi-process job unexpectedly flagged gpu_over"
else
    bad "multi-process GPU job submission failed"
fi

if [ "$GPU_COUNT" -ge 2 ]; then
    hdr "actual multi-GPU CUDA job"
    MG_OUT="$RUN/multi_gpu.out"
    MG_SCRIPT="$RUN/multi_gpu_test.sh"
    cat > "$MG_SCRIPT" <<EOF
#!/bin/sh
"$PROBE" cuda 32 4 > "$MG_OUT" 2>&1
echo "cuda_rc=\$?" >> "$MG_OUT"
EOF
    chmod 755 "$MG_SCRIPT"
    MJOB=$("$C" -g "0=512M,1=512M" "$MG_SCRIPT" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
    if [ -n "$MJOB" ]; then
        JOB_IDS="$JOB_IDS $MJOB"
        sleep 1.2
        IDS=$(json_field "$MJOB" 'len(d.get("gpu_ids") or [])')
        [ "$IDS" = "2" ] && ok "multi-GPU job assigned 2 distinct GPUs" \
            || bad "multi-GPU ids=$IDS"
        wait_job_state "$MJOB" '^(finished|failed)' 150 >/dev/null || true
        grep -q '^CUDA_OK devices=2' "$MG_OUT" && \
            grep -q 'CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=0=512M,1=512M' "$MG_OUT" \
            && ok "multi-GPU CUDA test saw 2 devices and both limits" \
            || bad "multi-GPU CUDA output wrong: $(cat "$MG_OUT")"
    else
        bad "multi-GPU job submission failed"
    fi
else
    hdr "multi-GPU rejection on single-GPU host"
    OUT=$("$C" -g "0=512M,1=512M" sleep 1 2>&1 || true)
    echo "$OUT" | grep -qiE 'only 1|available|2 GPUs' \
        && ok "requesting 2 GPUs on 1-GPU host rejected" \
        || bad "multi-GPU request not rejected: $OUT"
fi

hdr "GPU pause keeps reservation; wall-time timeout skipped"
PJOB=$("$C" -g "0=64M" sleep 20 2>&1 | sed -n 's/^New JobID: //p' | head -1)
JOB_IDS="$JOB_IDS $PJOB"
sleep 0.8
BEFORE=$(db_query "SELECT gpu_alloc_mem FROM GpuJobs WHERE jobid=$PJOB")
[ -n "$BEFORE" ] && [ "$BEFORE" != "0" ] && [ "$BEFORE" != "" ] \
    && ok "GpuJobs row has allocated memory ($BEFORE bytes)" \
    || bad "GpuJobs allocation missing before pause"
"$C" --pause "$PJOB" >/dev/null 2>&1
wait_job_state "$PJOB" '^pause' 80 >/dev/null || bad "GPU job did not pause"
ST=$(db_query "SELECT state FROM GpuJobs WHERE jobid=$PJOB")
AFTER=$(db_query "SELECT gpu_alloc_mem FROM GpuJobs WHERE jobid=$PJOB")
[ "$ST" = "3" ] && ok "GpuJobs state updated to PAUSE (3)" || bad "GpuJobs state $ST"
[ "$AFTER" = "$BEFORE" ] && ok "paused GPU job did NOT release its GPU memory reservation" \
    || bad "GPU allocation changed on pause: $BEFORE -> $AFTER"
"$C" --cont "$PJOB" >/dev/null 2>&1
wait_job_state "$PJOB" '^running' 80 >/dev/null || bad "GPU job did not resume"
"$C" -k "$PJOB" >/dev/null 2>&1 || true
wait_job_state "$PJOB" '^(finished|failed)' 120 >/dev/null || true

TJOB=$("$C" -g "0=64M" --wtime 1s sleep 4 2>&1 \
        | sed -n 's/^New JobID: //p' | head -1)
JOB_IDS="$JOB_IDS $TJOB"
sleep 2.5
TST=$("$C" -s "$TJOB" 2>/dev/null | tr -d '\r\n')
[ "$TST" = "running" ] && ok "GPU job is exempt from 1s wall-time auto timeout/requeue" \
    || bad "GPU job was auto-timeout-requeued (state '$TST')"
"$C" -k "$TJOB" >/dev/null 2>&1 || true
wait_job_state "$TJOB" '^(finished|failed)' 120 >/dev/null || true

hdr "SQLite crash recovery (RUNNING + PAUSED + QUEUED GPU jobs)"
RJOB=$("$C" -g "0=512M" "$PROBE" cuda 64 20 2>&1 \
        | sed -n 's/^New JobID: //p' | head -1)
JOB_IDS="$JOB_IDS $RJOB"
sleep 1
[ "$("$C" -s "$RJOB" 2>/dev/null | tr -d '\r\n')" = "running" ] \
    && ok "crash-recovery RUNNING GPU probe job $RJOB started" \
    || bad "crash test running job failed"
PAUSED=$("$C" -g "0=64M" sleep 30 2>&1 | sed -n 's/^New JobID: //p' | head -1)
JOB_IDS="$JOB_IDS $PAUSED"
sleep 0.7
"$C" --pause "$PAUSED" >/dev/null 2>&1
wait_job_state "$PAUSED" '^pause' 80 >/dev/null || bad "crash test pause failed"
QJOB=$("$C" -g "0=${TOTAL_MIB}M" sleep 2 2>&1 | sed -n 's/^New JobID: //p' | head -1)
JOB_IDS="$JOB_IDS $QJOB"
sleep 0.6
[ "$("$C" -s "$QJOB" 2>/dev/null | tr -d '\r\n')" = "queued" ] \
    && ok "queued GPU job $QJOB waits while GPU is occupied" \
    || bad "expected queued GPU job, got '$("$C" -s "$QJOB" 2>/dev/null)'"
read -r RPID RCG <<<"$(job_pid_and_cg "$RJOB")"

stop_server_sigkill
[ -d "/proc/$RPID" ] && ok "RUNNING GPU job process survives hub SIGKILL" \
    || bad "GPU job died with hub"
[ -d "$RCG" ] && ok "GPU job cgroup survives hub SIGKILL" || bad "GPU cgroup vanished"
if [ "$CGROUP_V2" = "0" ] && [ -d "$RCG" ]; then
    grep -qx "$RPID" "$RCG/cgroup.procs" 2>/dev/null \
        && ok "v1 devices cgroup retains RUNNING PID $RPID across hub SIGKILL" \
        || bad "v1 devices cgroup lost the RUNNING PID across hub SIGKILL"
fi

# Simulate a crash between GPU-row write and Jobs-row insert: orphan row must
# be cleaned at the next startup and must never poison a CPU job.
db_query "INSERT OR REPLACE INTO GpuJobs(jobid,state,spec,gpu_ids,gpu_req_mem,gpu_alloc_mem,gpu_max_mem,over_flag) VALUES(999999,0,'0=1G','','','','',0)" >/dev/null
start_server && ok "GPU hub restarted after SIGKILL" \
    || { bad "restart failed"; tail -40 "$LOG"; exit 2; }
for j in "$RJOB" "$PAUSED" "$QJOB"; do
    for _ in $(seq 1 150); do
        S=$("$C" -s "$j" 2>/dev/null | tr -d '\r\n')
        case "$j:$S" in
            "$RJOB":running*|"$PAUSED":pause*|"$QJOB":queued*) break ;;
        esac
        sleep 0.1
    done
done
[ "$("$C" -s "$RJOB" 2>/dev/null | tr -d '\r\n')" = "running" ] \
    && ok "RUNNING GPU job restored and client reconnected" \
    || bad "RUNNING restore state '$("$C" -s "$RJOB" 2>/dev/null)'"
[ "$("$C" -s "$PAUSED" 2>/dev/null | tr -d '\r\n')" = "pause" ] \
    && ok "PAUSED GPU job restored as pause" \
    || bad "PAUSED restore state '$("$C" -s "$PAUSED" 2>/dev/null)'"
[ "$("$C" -s "$QJOB" 2>/dev/null | tr -d '\r\n')" = "queued" ] \
    && ok "QUEUED GPU job restored in queue" \
    || bad "QUEUED restore state '$("$C" -s "$QJOB" 2>/dev/null)'"
for j in "$RJOB" "$PAUSED"; do
    ACC=$(db_query "SELECT gpu_alloc_mem FROM GpuJobs WHERE jobid=$j")
    [ -n "$ACC" ] && [ "$ACC" != "" ] && [ "$ACC" != "0" ] \
        && ok "job $j GPU allocation row restored ($ACC bytes)" \
        || bad "job $j GPU row missing allocation after restart"
done
ORPH=$(db_query "SELECT COUNT(*) FROM GpuJobs WHERE jobid=999999")
[ "$ORPH" = "0" ] && ok "orphan GpuJobs row cleaned on startup" \
    || bad "orphan GpuJobs row survived restart"
# A CPU job must still be blocked from GPU after restart (policy restored/new).
if [ -n "$DEV_PATHS" ]; then
    POST_OUT="$RUN/post_cpu.out"
    POST_SCRIPT="$RUN/post_cpu.sh"
    cat > "$POST_SCRIPT" <<EOF
#!/bin/sh
"$PROBE" cuda 0 0 > "$POST_OUT" 2>&1
echo "cuda_rc=\$?" >> "$POST_OUT"
EOF
    chmod 755 "$POST_SCRIPT"
    POSTJ=$("$C" "$POST_SCRIPT" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
    JOB_IDS="$JOB_IDS $POSTJ"
    wait_job_state "$POSTJ" '^(finished|failed)' 120 >/dev/null || true
    grep -q 'cuda_rc=[1-9]' "$POST_OUT" \
        && ok "post-restart CPU job still denied CUDA" \
        || bad "post-restart CPU job used GPU: $(cat "$POST_OUT")"
fi
# Resume paused across crash, then finish all three.
"$C" --cont "$PAUSED" >/dev/null 2>&1
wait_job_state "$PAUSED" '^running' 120 >/dev/null || bad "restored pause did not resume"
for j in "$RJOB" "$PAUSED"; do "$C" -k "$j" >/dev/null 2>&1 || true; done
wait_job_state "$RJOB" '^(finished|failed)' 150 >/dev/null || true
wait_job_state "$PAUSED" '^(finished|failed)' 150 >/dev/null || true
wait_job_state "$QJOB" '^(finished|failed)' 200 >/dev/null || true
for j in "$RJOB" "$PAUSED" "$QJOB"; do
    ST=$(db_query "SELECT state FROM GpuJobs WHERE jobid=$j")
    [ "$ST" = "4" ] && ok "finished GPU job $j recorded state=FINISHED" \
        || bad "job $j GpuJobs final state '$ST'"
    for _ in $(seq 1 100); do
        job_group_exists "$j" || break
        sleep 0.05
    done
    job_group_exists "$j" \
        && bad "job $j cgroup left behind after cleanup" \
        || ok "job $j cgroup removed after finish"
done
LIST=$("$C" -l 2>&1 | head -1)
echo "$LIST" | grep -q 'GPU: \[0%\]' \
    && ok "GPU usage returns to 0% after crash-recovered jobs finish ($LIST)" \
    || bad "GPU usage not released after recovery: $LIST"

hdr "over-memory policy against real CUDA usage (requires numeric nvidia-smi)"
HOLD_OUT="$RUN/over.out"
HOLDS="$RUN/over_test.sh"
cat > "$HOLDS" <<EOF
#!/bin/sh
"$PROBE" cuda 256 8 > "$HOLD_OUT" 2>&1
EOF
chmod 755 "$HOLDS"
OMP_MPS=0
[ -S /tmp/localtasker-mps/control ] && OMP_MPS=1
if [ "$OMP_MPS" = "1" ]; then
    skip "native shared MPS is active and its pinned-memory limit prevents allocating over the request; overuse increase/kill is covered by policy/unit tests"
    NUMERIC=0
else
OJOB=$("$C" -g "0=64M" "$HOLDS" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
JOB_IDS="$JOB_IDS $OJOB"
sleep 3
SMI=$("$C" -i "$OJOB" 2>&1)
JPID=$(printf '%s\n' "$SMI" | sed -n 's/.*PID: \([0-9]*\).*/\1/p' | head -1)
APPS=$(nvidia-smi --query-compute-apps=pid,gpu_bus_id,used_memory --format=csv,noheader,nounits 2>/dev/null || true)
NUMERIC=0
if printf '%s\n' "$APPS" | grep -qE '^[[:space:]]*[0-9]+,[^,]*,[[:space:]]*[0-9]+'; then
    NUMERIC=1
fi
fi
if [ "$NUMERIC" != "1" ]; then
    if [ "$OMP_MPS" = "0" ]; then
        skip "nvidia-smi used_memory is not numeric on this driver (WSL reports [N/A]); overuse increase/kill tested by unit harness, not here"
        "$C" -k "$OJOB" >/dev/null 2>&1 || true
        wait_job_state "$OJOB" '^(finished|failed)' 120 >/dev/null || true
    fi
else
    OVER=$(json_field "$OJOB" 'd.get("gpu_over")')
    ALLOC=$(json_field "$OJOB" 'd.get("gpu_alloc_mb",[0])[0]')
    [ "$OVER" = "True" ] && ok "increase policy flagged gpu_over=true" \
        || bad "increase policy did not detect overage (over=$OVER)"
    python3 - "$ALLOC" <<'PY' && ok "increase policy charged overage into gpu_alloc_mb ($ALLOC)" \
        || bad "increase policy did not increase allocation ($ALLOC)"
import sys
sys.exit(0 if float(sys.argv[1]) > 64 else 1)
PY
    "$C" -k "$OJOB" >/dev/null 2>&1 || true
    wait_job_state "$OJOB" '^(finished|failed)' 120 >/dev/null || true

    hdr "over-memory kill policy against real CUDA usage"
    stop_server_sigkill
    sed -i 's/^GPU_MEMORY_POLICY *= *increase/GPU_MEMORY_POLICY = kill/' "$CFG"
    start_server || { bad "restart for kill policy failed"; exit 2; }
    KOUT="$RUN/kill.out"
    KSCR="$RUN/kill_test.sh"
    cat > "$KSCR" <<EOF
#!/bin/sh
"$PROBE" cuda 256 15 > "$KOUT" 2>&1
EOF
    chmod 755 "$KSCR"
    KJOB=$("$C" -g "0=64M" "$KSCR" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
    JOB_IDS="$JOB_IDS $KJOB"
    for _ in $(seq 1 150); do
        KST=$("$C" -s "$KJOB" 2>/dev/null | tr -d '\r\n')
        case "$KST" in running|queued) sleep 0.1 ;; *) break ;; esac
    done
    case "$KST" in
        finished*|failed*) ok "kill policy terminated over-memory GPU job (state '$KST')" ;;
        *) bad "kill policy did not terminate job (state '$KST')" ;;
    esac
    OF=$(db_query "SELECT over_flag FROM GpuJobs WHERE jobid=$KJOB")
    [ "$OF" = "1" ] && ok "GpuJobs over_flag=1 after kill policy" \
        || bad "GpuJobs over_flag '$OF' after kill"
fi

hdr "result"
echo "  pass=$PASS fail=$FAIL skip=$SKIP"
if [ "$FAIL" -gt 0 ]; then
    echo "FAILED: see $WORK/gpu-root-selftest.log and server artefacts in $WORK"
    exit 1
fi
echo "ALL GPU ROOT TESTS PASSED"
exit 0
