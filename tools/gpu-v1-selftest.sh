#!/bin/bash
# cgroups v1 GPU scheduling + device-policy selftest (non-root channel).
#
# The production v1 GPU server needs root and writable cgroup controllers, so
# this script runs the real release v1 binary as uid 0 inside a user+mount+cgroup
# namespace, mounts a tmpfs over /sys/fs/cgroup, and emulates the v1 cgroup
# files a kernel would create. It compiles the real server/client and exercises
# actual GPU scheduling on the host GPU (CUDA allocation, GPU reservation,
# pause/resume, SQLite crash recovery), while recording every devices.deny /
# devices.allow rule the production code writes for each job.
#
# The emulated files do NOT enforce device access at the kernel level; the
# recorded deny-rule set is checked against the Linux v1 devices-controller
# semantics (default-allow + exact deny exceptions). Actual kernel denial is
# verified by tools/gpu-root-selftest.sh on a real v1 host as root.
#
#   ./tools/gpu-v1-selftest.sh
#   KEEP=0 ./tools/gpu-v1-selftest.sh    # remove temp artifacts
#
# Exit status: 0 on pass, 1 on test failure, 2 on environment/setup error.

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 2

if ! command -v nvidia-smi >/dev/null 2>&1; then
    echo "gpu-v1-selftest: nvidia-smi not found; needs an NVIDIA host" >&2
    exit 2
fi

if [ "${LT_GPU_V1_INNER:-0}" != "1" ]; then
    if ! unshare -Ur -m -C true >/dev/null 2>&1; then
        echo "gpu-v1-selftest: user namespaces are unavailable; skipping" >&2
        exit 0
    fi
    exec unshare -Ur -m -C env LT_GPU_V1_INNER=1 bash "$0" "$@"
fi

PASS=0
FAIL=0
SKIP=0
ok()   { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
skip() { SKIP=$((SKIP+1)); printf '  skip  %s\n' "$1"; }
hdr()  { printf '\n=== %s ===\n' "$1"; }

OUT_BASE=${LT_GPU_V1_TEST_OUTDIR:-/tmp/opencode}
WORK=$(mktemp -d "$OUT_BASE/lt-gpu-v1-selftest.XXXXXX")
BIN="$WORK/bin"
RUN="$WORK/run"
RULES="$WORK/rules"
CFG="$RUN/config.ini"
SOCK="$RUN/socket.root"
DB="$RUN/lt.db"
LOG="$RUN/server.log"
PROBE="$BIN/gpu_probe"
EMU="$BIN/cg_emu.so"
EMU_MAIN="$EMU"
HUB_PID=
JOB_IDS=""
GPU_SCRIPT="$RUN/gpu_test.sh"
GPU_OUT="$RUN/gpu.out"
TOTAL_MIB=$(nvidia-smi --query-gpu=memory.total --format=csv,noheader,nounits 2>/dev/null | head -1 | tr -d ' ')

mkdir -p "$BIN" "$RUN" "$RULES"

MPS_PREEXISTED=0
if pgrep -f 'nvidia-cuda-mps-control -d' >/dev/null 2>&1; then
    MPS_PREEXISTED=1
fi

shutdown_mps_if_ours() {
    # Only quit the shared MPS service if it was started by this test's server
    # (the crash-recovery SIGKILL leaves it running, and the restarted server
    # does not own it).
    [ "$MPS_PREEXISTED" = "0" ] || return 0
    if [ -x /usr/bin/nvidia-cuda-mps-control ]; then
        printf 'quit\n' | \
            env CUDA_MPS_PIPE_DIRECTORY=/tmp/localtasker-mps \
                CUDA_MPS_LOG_DIRECTORY=/tmp/localtasker-mps/log \
                /usr/bin/nvidia-cuda-mps-control >/dev/null 2>&1 || true
    fi
    rm -rf /tmp/localtasker-mps 2>/dev/null || true
}

cleanup() {
    if [ -n "$HUB_PID" ] && kill -0 "$HUB_PID" 2>/dev/null; then
        for j in $JOB_IDS; do
            [ -S "$SOCK" ] && LT_SOCKET="$SOCK" "$BIN/local-tasker" -k "$j" \
                >/dev/null 2>&1 || true
        done
        kill -TERM "$HUB_PID" 2>/dev/null || true
        wait "$HUB_PID" 2>/dev/null || true
    fi
    pkill -KILL -f "$RUN/" 2>/dev/null || true
    pkill -KILL -f "$BIN/local-tasker " 2>/dev/null || true
    shutdown_mps_if_ours
    if [ "${KEEP:-1}" = "1" ]; then
        echo "artifacts kept in $WORK"
    else
        rm -rf "$WORK"
    fi
}
trap cleanup EXIT INT TERM

exec > >(tee "$WORK/gpu-v1-selftest.log") 2>&1

hdr "user namespace / fake cgroup v1 tree"
mount -t tmpfs tmpfs /sys/fs/cgroup 2>/dev/null \
    || { echo "cannot mount tmpfs over /sys/fs/cgroup" >&2; exit 2; }
mkdir -p /sys/fs/cgroup/cpu /sys/fs/cgroup/cpuacct \
         /sys/fs/cgroup/memory /sys/fs/cgroup/freezer \
         /sys/fs/cgroup/devices /sys/fs/cgroup/cpuset
for d in cpu cpuacct memory freezer devices cpuset; do
    : > "/sys/fs/cgroup/$d/cgroup.procs"
done
printf 'a *:* rwm\n' > /sys/fs/cgroup/devices/devices.list
: > /sys/fs/cgroup/devices/devices.deny
: > /sys/fs/cgroup/devices/devices.allow
printf '100000\n' > /sys/fs/cgroup/cpu/cpu.cfs_period_us
printf '%s\n' '-1' > /sys/fs/cgroup/cpu/cpu.cfs_quota_us
printf 'THAWED\n' > /sys/fs/cgroup/freezer/freezer.state
printf '0\n' > /sys/fs/cgroup/cpuacct/cpuacct.usage
printf '0\n' > /sys/fs/cgroup/cpuacct/cpuacct.usage_user
printf '0\n' > /sys/fs/cgroup/cpuacct/cpuacct.usage_sys
printf 'user 0\nsystem 0\n' > /sys/fs/cgroup/cpuacct/cpuacct.stat
printf 'rss 0\n' > /sys/fs/cgroup/memory/memory.stat
printf '0\n' > /sys/fs/cgroup/memory/memory.usage_in_bytes
ok "tmpfs cgroup v1 controllers mounted (cpu/cpuacct/memory/freezer/devices/cpuset)"

hdr "build private v1 GPU binaries, CUDA probe and cgroup emulator"
if ! make OBJDIR="$WORK/obj" GPU=1 CGROUP_V2=0 LT_CPU_BIND=0 PID_CLEANER=0 \
     DEBUG=0 CLIENT="$BIN/local-tasker" SERVER="$BIN/local-taskerhub" \
     >"$WORK/build.log" 2>&1; then
    echo "private v1 GPU build failed; see $WORK/build.log" >&2
    tail -40 "$WORK/build.log" >&2
    exit 2
fi
if "$BIN/local-tasker" -V | grep -q 'cgroups v1, cpu-bind off, gpu on, release'; then
    ok "built GPU release binaries: $("$BIN/local-tasker" -V | sed -n '2p')"
else
    bad "binary variant wrong: $("$BIN/local-tasker" -V | head -2)"
    exit 2
fi
if ! cc -std=gnu11 -Wall -O2 -o "$PROBE" tools/gpu_probe.c -ldl \
     >"$WORK/probe-build.log" 2>&1; then
    echo "gpu_probe.c failed to compile" >&2
    cat "$WORK/probe-build.log" >&2
    exit 2
fi
"$PROBE" cuda 0 0 >/dev/null 2>&1 \
    && ok "host CUDA driver accessible from user namespace" \
    || { echo "CUDA probe failed in namespace" >&2; exit 2; }

# ---- LD_PRELOAD cgroup v1 filesystem emulator -------------------------------
# Creates the files a real cgroup v1 kernel would auto-create synchronously
# on mkdir; trims cgroup.procs when the server SIGKILLs a member (as the
# kernel does when a task exits); lets rmdir remove emulated files; records
# devices.deny/devices.allow command-file writes into $CG_RULE_LOG_DIR.
cat > "$WORK/cg_emu.c" <<'EMU'
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int (*real_mkdir)(const char *, mode_t);
static int (*real_rmdir)(const char *);
static ssize_t (*real_write)(int, const void *, size_t);
static pid_t (*real_kill)(pid_t, int);

__attribute__((constructor)) static void emu_init(void) {
    real_mkdir = dlsym(RTLD_NEXT, "mkdir");
    real_rmdir = dlsym(RTLD_NEXT, "rmdir");
    real_write = dlsym(RTLD_NEXT, "write");
    real_kill = dlsym(RTLD_NEXT, "kill");
}

static void touch(const char *dir, const char *name, const char *content) {
    char path[PATH_MAX];
    int fd;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        if (content && *content) (void)real_write(fd, content, strlen(content));
        close(fd);
    }
}

static void emulate_dir(const char *path) {
    const char *base = strrchr(path, '/');
    if (base != NULL) base++;
    if (base == NULL || strncmp(base, "LOCALTASKER_", 12) != 0) return;
    if (strstr(path, "/cpuacct/") != NULL) {
        touch(path, "cgroup.procs", "");
        touch(path, "cpuacct.usage", "0\n");
        touch(path, "cpuacct.usage_user", "0\n");
        touch(path, "cpuacct.usage_sys", "0\n");
        touch(path, "cpuacct.stat", "user 0\nsystem 0\n");
    } else if (strstr(path, "/memory/") != NULL) {
        touch(path, "cgroup.procs", "");
        touch(path, "memory.stat", "rss 0\n");
        touch(path, "memory.usage_in_bytes", "0\n");
    } else if (strstr(path, "/freezer/") != NULL) {
        touch(path, "cgroup.procs", "");
        touch(path, "freezer.state", "THAWED\n");
    } else if (strstr(path, "/devices/") != NULL) {
        touch(path, "cgroup.procs", "");
        touch(path, "devices.deny", "");
        touch(path, "devices.allow", "");
        touch(path, "devices.list", "a *:* rwm\n");
    } else if (strstr(path, "/cpuset/") != NULL) {
        touch(path, "cgroup.procs", "");
        touch(path, "cpuset.cpus", "");
        touch(path, "cpuset.mems", "");
    } else if (strstr(path, "/cpu/") != NULL) {
        touch(path, "cgroup.procs", "");
        touch(path, "cpu.cfs_period_us", "100000\n");
        touch(path, "cpu.cfs_quota_us", "-1\n");
    }
}

int mkdir(const char *path, mode_t mode) {
    int rc = real_mkdir(path, mode);
    if (rc == 0 && strstr(path, "/sys/fs/cgroup/") != NULL &&
        strstr(path, "LOCALTASKER_") != NULL)
        emulate_dir(path);
    return rc;
}

static int under_cgroup(const char *path) {
    return strstr(path, "/sys/fs/cgroup/") != NULL &&
           strstr(path, "LOCALTASKER_") != NULL;
}

int rmdir(const char *path) {
    if (under_cgroup(path)) {
        DIR *d = opendir(path);
        if (d != NULL) {
            struct dirent *e;
            char p[PATH_MAX];
            while ((e = readdir(d)) != NULL) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                    continue;
                snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
                unlink(p);
            }
            closedir(d);
        }
    }
    return real_rmdir(path);
}

static int ends_with(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static void log_rule_write(const char *target, const char *buf, size_t count) {
    const char *rule_dir = getenv("CG_RULE_LOG_DIR");
    char group[256];
    const char *slash;
    const char *prev;
    char logpath[PATH_MAX];
    size_t glen;
    int fd;

    if (rule_dir == NULL || target == NULL)
        return;
    if (!ends_with(target, "/devices.deny") &&
        !ends_with(target, "/devices.allow"))
        return;
    if (strstr(target, "/sys/fs/cgroup/devices/") == NULL)
        return;
    slash = strrchr(target, '/');
    if (slash == NULL)
        return;
    prev = slash;
    while (prev > target && prev[-1] != '/')
        prev--;
    glen = (size_t)(slash - prev);
    if (glen == 0 || glen >= sizeof(group))
        return;
    memcpy(group, prev, glen);
    group[glen] = '\0';
    snprintf(logpath, sizeof(logpath), "%s/%s.%s", rule_dir, group,
             ends_with(target, "/devices.deny") ? "deny.log" : "allow.log");
    fd = open(logpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        (void)real_write(fd, buf, count);
        close(fd);
    }
}

ssize_t write(int fd, const void *buf, size_t count) {
    char link[64];
    char target[PATH_MAX];
    ssize_t n;
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, target, sizeof(target) - 1);
    if (n > 0) {
        target[n] = '\0';
        if (under_cgroup(target) &&
            (ends_with(target, "/devices.deny") ||
             ends_with(target, "/devices.allow"))) {
            log_rule_write(target, (const char *)buf, count);
            return (ssize_t)count;
        }
    }
    return real_write(fd, buf, count);
}

/* The kernel removes a task from every cgroup when it dies. The server's
 * cleanup path sends SIGKILL to the recorded PIDs before rmdir; emulate the
 * resulting cgroup.procs emptying so cleanup does not spin 100 retries. */
static void clear_fake_procs(pid_t pid) {
    static const char *const dirs[] = {
        "/sys/fs/cgroup/cpu", "/sys/fs/cgroup/freezer",
        "/sys/fs/cgroup/cpuacct", "/sys/fs/cgroup/memory",
        "/sys/fs/cgroup/devices", "/sys/fs/cgroup/cpuset", NULL
    };
    int i;
    for (i = 0; dirs[i] != NULL; i++) {
        DIR *d = opendir(dirs[i]);
        struct dirent *e;
        if (d == NULL) continue;
        while ((e = readdir(d)) != NULL) {
            char path[PATH_MAX];
            FILE *fp;
            char line[64];
            int hit = 0;
            if (strncmp(e->d_name, "LOCALTASKER_", 12) != 0) continue;
            snprintf(path, sizeof(path), "%s/%s/cgroup.procs", dirs[i],
                     e->d_name);
            fp = fopen(path, "r");
            if (fp == NULL) continue;
            while (fgets(line, sizeof(line), fp) != NULL) {
                if (atoi(line) == (int)pid) { hit = 1; break; }
            }
            fclose(fp);
            if (hit) {
                fp = fopen(path, "w");
                if (fp != NULL) { fputs("", fp); fclose(fp); }
            }
        }
        closedir(d);
    }
}

int kill(pid_t pid, int sig) {
    int rc = real_kill(pid, sig);
    if (pid > 0 && sig == SIGKILL)
        clear_fake_procs(pid);
    return rc;
}
EMU
if ! cc -shared -fPIC -O2 -Wall -o "$EMU" "$WORK/cg_emu.c" -ldl \
     >"$WORK/emu-build.log" 2>&1; then
    echo "cgroup emulator failed to compile" >&2
    cat "$WORK/emu-build.log" >&2
    exit 2
fi
ok "built cgroup v1 emulation preload"

# Rule-set validator: parses the recorded devices.deny/devices.allow writes and
# checks them against the v1 devices-controller default-allow model.
cat > "$WORK/rule_check.py" <<'PY'
import os, re, stat, sys

role = sys.argv[1]
deny_log, allow_log = sys.argv[2], sys.argv[3]
assigned = {int(x) for x in sys.argv[4].split(",") if x != ""}

def read_rules(path):
    rules = set()
    if not os.path.exists(path):
        return rules
    with open(path) as f:
        for line in f:
            m = re.match(r'^c (\d+):(\d+) rwm$', line.strip())
            if m:
                rules.add((int(m.group(1)), int(m.group(2))))
            elif line.strip():
                raise AssertionError("unexpected rule line %r" % line)
    return rules

def scan_nodes():
    pairs = {}
    def add(name, path):
        try:
            st = os.stat(path)
        except OSError:
            return
        if not stat.S_ISCHR(st.st_mode):
            return
        maj, min_ = os.major(st.st_rdev), os.minor(st.st_rdev)
        shared = (name in ("nvidiactl", "nvidia-uvm", "nvidia-uvm-tools",
                           "nvidia-modeset", "dxg")
                  or path.startswith("/dev/nvidia-caps/"))
        pairs[(maj, min_)] = (name, shared)
    for n in os.listdir("/dev"):
        if n.startswith("nvidia") or n == "dxg":
            add(n, "/dev/" + n)
    if os.path.isdir("/dev/nvidia-caps"):
        for n in os.listdir("/dev/nvidia-caps"):
            add(n, "/dev/nvidia-caps/" + n)
    # Static entries the implementation always gates.
    pairs.setdefault((10, 258), ("dxg", True))
    return pairs

nodes = scan_nodes()
non195 = {p for p in nodes if p[0] != 195}
shared = {p for p, (_, sh) in nodes.items() if sh}
denied = read_rules(deny_log)
allowed_writes = read_rules(allow_log)
assert not allowed_writes, "devices.allow writes unexpected: %r" % allowed_writes

if role == "cpu":
    expect = {(195, m) for m in range(256)} | non195
else:
    allow195 = assigned | {254, 255}
    expect = {(195, m) for m in range(256) if m not in allow195}
    expect |= {p for p in non195 if p not in shared}

if denied != expect:
    missing = sorted(expect - denied)[:10]
    extra = sorted(denied - expect)[:10]
    raise AssertionError("deny rule set mismatch role=%s missing=%r extra=%r"
                         % (role, missing, extra))

# Evaluate the model policy: default-allow with exact deny exceptions.
def is_denied(major, minor):
    return (major, minor) in denied

if role == "cpu":
    assert is_denied(195, 0) and is_denied(195, 1)
    assert is_denied(10, 258)
    assert is_denied(504, 0)
    assert not is_denied(1, 3)
else:
    assert not is_denied(195, 0)
    assert not is_denied(195, 254) and not is_denied(195, 255)
    assert is_denied(195, 1) and is_denied(195, 2)
    assert not is_denied(504, 0) and not is_denied(507, 1)
    assert not is_denied(10, 258)
    assert not is_denied(1, 3)
print("OK")
PY

FIRST_JOBID=$(( 8100000 + ($$ % 800000) ))
cat > "$CFG" <<EOF
[global]
LT_SERVICE_NAME = gpu_v1_selftest
LT_SLOTS = 4
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = $FIRST_JOBID
LT_LOGFILE_PATH = $RUN/lt_log.txt
LT_SQLITE_PATH = $DB
LT_MAXFINISHED = 100
LT_MAXCONN = 64
LT_RSS_INTERVAL = 1

[GPU.config]
GPU_ID = "0"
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
    LD_PRELOAD="$EMU" CG_RULE_LOG_DIR="$RULES" \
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
wait_job_state() { # $1 job, $2 ERE, $3 tries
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
job_pid() { # $1 job
    "$C" -i "$1" 2>&1 | sed -n 's/.*PID: \([0-9]*\).*/\1/p' | head -1
}
wait_job_pid() { # $1 job
    local p=""
    for _ in $(seq 1 80); do
        p=$(job_pid "$1")
        if [ -n "$p" ]; then echo "$p"; return 0; fi
        sleep 0.1
    done
    echo ""
    return 1
}
json_field() {
    "$C" -M json -J "$1" 2>/dev/null | python3 -c '
import json,sys
data=json.load(sys.stdin)
d=data[0] if isinstance(data,list) and data else {}
print(eval(sys.argv[1], {"d": d}))
' "$2"
}
wait_devices_gone() { # $1 group
    local p="/sys/fs/cgroup/devices/$1"
    for _ in $(seq 1 100); do
        [ ! -d "$p" ] && return 0
        sleep 0.05
    done
    return 1
}
rule_line_count() { # $1 group $2 deny|allow
    local f="$RULES/$1.$2.log"
    [ -f "$f" ] && wc -l < "$f" | tr -d ' ' || echo 0
}

hdr "server startup on emulated cgroups v1 with GPU support"
start_server && ok "v1 GPU hub started in user namespace" \
    || { bad "hub did not start"; tail -40 "$LOG"; tail -20 "$SOCK.error" 2>/dev/null; exit 2; }
grep -q 'cgroups=v1' "$SOCK.error" 2>/dev/null \
    && ok "diagnostic banner reports cgroups=v1" || bad "cgroups=v1 missing from banner"
grep -q 'gpu=on' "$SOCK.error" 2>/dev/null \
    && ok "diagnostic banner reports gpu=on" || bad "gpu=on missing from banner"
LIST=$("$C" -l --gpu-detail 2>&1)
echo "$LIST" | grep -q 'GPU: \[' \
    && ok "list header shows GPU status" || bad "GPU status missing: $LIST"
echo "$LIST" | grep -q '^GPU 0:' \
    && ok "list --gpu-detail shows GPU 0" || bad "GPU detail missing"
if grep -q 'nvidia-cuda-mps-control not found' "$SOCK.error" "$LOG" 2>/dev/null; then
    skip "nvidia-cuda-mps-control missing; MPS unavailable"
else
    ok "shared MPS service ensured on v1 server"
    MPS_READY=0
    for _ in $(seq 1 50); do
        if [ -S /tmp/localtasker-mps/control ]; then
            MPS_READY=1
            break
        fi
        sleep 0.1
    done
    [ "$MPS_READY" = "1" ] && ok "shared MPS control socket is ready" \
        || bad "shared MPS server did not become ready"
fi

hdr "pure CPU job: exact deny policy, pause/resume, cleanup"
CJOB=$("$C" -N 1 sleep 30 2>&1 | sed -n 's/^New JobID: //p' | head -1)
[ -n "$CJOB" ] && { JOB_IDS="$JOB_IDS $CJOB"; ok "CPU job $CJOB submitted"; } \
    || bad "CPU job submission failed"
wait_job_state "$CJOB" '^running' 80 >/dev/null || bad "CPU job did not start"
CPID=$(wait_job_pid "$CJOB")
CGRP="LOCALTASKER_${CJOB}_${CPID}"
CDEV="/sys/fs/cgroup/devices/$CGRP"
[ -n "$CPID" ] && [ -d "$CDEV" ] \
    && ok "devices cgroup created: devices/$CGRP" \
    || bad "devices cgroup missing: $CDEV"
grep -qx "$CPID" "$CDEV/cgroup.procs" 2>/dev/null \
    && ok "job PID $CPID attached to devices cgroup.procs" \
    || bad "PID not attached to devices cgroup"
CDENY="$RULES/$CGRP.deny.log"
CALLOW="$RULES/$CGRP.allow.log"
if python3 "$WORK/rule_check.py" cpu "$CDENY" "$CALLOW" "" >"$WORK/cpucheck.out" 2>&1; then
    ok "CPU devices.deny denies all 256 NVIDIA minors + scanned uvm/caps/dxg (no allows)"
else
    bad "CPU deny rules wrong: $(cat "$WORK/cpucheck.out")"
fi
CLINES=$(rule_line_count "$CGRP" deny)
"$C" --pause "$CJOB" >/dev/null 2>&1
wait_job_state "$CJOB" '^pause' 80 >/dev/null || bad "CPU job did not pause"
[ -d "$CDEV" ] && grep -qx "$CPID" "$CDEV/cgroup.procs" 2>/dev/null \
    && ok "pause keeps the devices cgroup and PID membership" \
    || bad "pause dropped devices cgroup/membership"
[ "$(rule_line_count "$CGRP" deny)" = "$CLINES" ] \
    && ok "pause does not rewrite device rules" || bad "rules changed on pause"
"$C" --cont "$CJOB" >/dev/null 2>&1
wait_job_state "$CJOB" '^running' 80 >/dev/null || bad "CPU job did not resume"
[ -d "$CDEV" ] && grep -qx "$CPID" "$CDEV/cgroup.procs" 2>/dev/null \
    && ok "resume retains devices cgroup and rules" \
    || bad "devices cgroup lost after resume"
"$C" -k "$CJOB" >/dev/null 2>&1 || true
wait_job_state "$CJOB" '^(finished|failed)' 120 >/dev/null || true
wait_devices_gone "$CGRP" && ok "job cleanup removes devices/$CGRP" \
    || bad "devices cgroup left behind after cleanup"

hdr "GPU job: per-GPU deny policy + actual CUDA allocation"
cat > "$GPU_SCRIPT" <<EOF
#!/bin/sh
RUNNER_PID=\$PPID
add_pid() {
    pid=\$1
    for base in /sys/fs/cgroup/cpu /sys/fs/cgroup/cpuacct \
                /sys/fs/cgroup/memory /sys/fs/cgroup/freezer \
                /sys/fs/cgroup/devices; do
        for d in "\$base"/LOCALTASKER_*_\${RUNNER_PID}; do
            [ -d "\$d" ] || continue
            f="\$d/cgroup.procs"
            if [ -s "\$f" ] && [ -n "\$(tail -c 1 "\$f")" ]; then
                printf '\n' >> "\$f"
            fi
            printf '%s\n' "\$pid" >> "\$f"
        done
    done
}
"$PROBE" cuda 64 4 > "$GPU_OUT" 2>&1 &
PP=\$!
add_pid "\$PP"
wait "\$PP"
echo "cuda_rc=\$?" >> "$GPU_OUT"
EOF
chmod 755 "$GPU_SCRIPT"
GJOB=$("$C" -g "0=512M" "$GPU_SCRIPT" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
[ -n "$GJOB" ] && { JOB_IDS="$JOB_IDS $GJOB"; ok "GPU job $GJOB submitted (-g 0=512M)"; } \
    || bad "GPU job submission failed"
wait_job_state "$GJOB" '^running' 80 >/dev/null || bad "GPU job did not start"
sleep 0.5
json_field "$GJOB" 'd.get("gpu_ids")' | grep -q '\[0\]' \
    && ok "JSON reports assigned GPU 0" || bad "JSON gpu_ids wrong"
json_field "$GJOB" 'd.get("gpu_req_mb")' | grep -q '512' \
    && ok "JSON reports requested 512 MiB" || bad "JSON gpu_req_mb wrong"
GPID=$(wait_job_pid "$GJOB")
GGRP="LOCALTASKER_${GJOB}_${GPID}"
GDEV="/sys/fs/cgroup/devices/$GGRP"
[ -n "$GPID" ] && [ -d "$GDEV" ] \
    && ok "devices cgroup created for GPU job: devices/$GGRP" \
    || bad "GPU devices cgroup missing: $GDEV"
grep -qx "$GPID" "$GDEV/cgroup.procs" 2>/dev/null \
    && ok "GPU job PID $GPID attached to devices cgroup" \
    || bad "GPU PID not in devices cgroup"
if python3 "$WORK/rule_check.py" gpu "$RULES/$GGRP.deny.log" \
     "$RULES/$GGRP.allow.log" "0" >"$WORK/gpucheck.out" 2>&1; then
    ok "GPU rules deny every 195 minor except assigned GPU 0 + control 254/255"
else
    bad "GPU deny rules wrong: $(cat "$WORK/gpucheck.out")"
fi
wait_job_state "$GJOB" '^(finished|failed)' 150 >/dev/null || bad "GPU job did not finish"
if grep -q '^CUDA_OK devices=1' "$GPU_OUT" && \
   grep -q 'CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=0=512M' "$GPU_OUT"; then
    ok "actual CUDA allocation succeeded on assigned GPU (64 MiB in 512M pinned limit)"
else
    bad "CUDA GPU test failed: $(cat "$GPU_OUT")"
fi
wait_devices_gone "$GGRP" && ok "finished GPU job removes devices/$GGRP" \
    || bad "GPU devices cgroup left behind"
skip "kernel-level /dev/nvidia* open denial is verified by tools/gpu-root-selftest.sh (needs real root v1 host)"
SINGLE_MB=$(json_field "$GJOB" 'd.get("gpu_max_mb",[0])[0]')
python3 - "$SINGLE_MB" <<'PY' && ok "single-process GPU job records actual peak gpu_max_mb=$SINGLE_MB MiB" \
    || bad "single-process gpu_max_mb missing/zero: '$SINGLE_MB'"
import sys
sys.exit(0 if float(sys.argv[1]) > 1 else 1)
PY

hdr "multi-process (MPI-like) GPU job: per-job memory aggregation"
MP_OUT="$RUN/mp_gpu.out"
MP_SCRIPT="$RUN/mp_gpu_test.sh"
cat > "$MP_SCRIPT" <<EOF
#!/bin/sh
PPID_VAL=\$PPID
add_pid() {
    pid=\$1
    for base in /sys/fs/cgroup/cpu /sys/fs/cgroup/cpuacct \
                /sys/fs/cgroup/memory /sys/fs/cgroup/freezer \
                /sys/fs/cgroup/devices; do
        for d in "\$base"/LOCALTASKER_*_\${PPID_VAL}; do
            [ -d "\$d" ] || continue
            f="\$d/cgroup.procs"
            if [ -s "\$f" ] && [ -n "\$(tail -c 1 "\$f")" ]; then
                printf '\n' >> "\$f"
            fi
            printf '%s\n' "\$pid" >> "\$f"
        done
    done
}
"$PROBE" cuda 64 5 > "$MP_OUT.1" 2>&1 &
P1=\$!
"$PROBE" cuda 64 5 > "$MP_OUT.2" 2>&1 &
P2=\$!
add_pid "\$P1"
add_pid "\$P2"
wait "\$P1"; R1=\$?
wait "\$P2"; R2=\$?
echo "rc1=\$R1 rc2=\$R2" > "$MP_OUT"
cat "$MP_OUT.1" >> "$MP_OUT"
cat "$MP_OUT.2" >> "$MP_OUT"
EOF
chmod 755 "$MP_SCRIPT"
MJOB=$("$C" -g "0=1G" "$MP_SCRIPT" 2>&1 | sed -n 's/^New JobID: //p' | head -1)
[ -n "$MJOB" ] && { JOB_IDS="$JOB_IDS $MJOB"; ok "multi-process GPU job $MJOB submitted (-g 0=1G)"; } \
    || bad "multi-process GPU job submission failed"
wait_job_state "$MJOB" '^running' 80 >/dev/null || bad "multi-process GPU job did not start"
MPID=$(wait_job_pid "$MJOB")
MGRP="LOCALTASKER_${MJOB}_${MPID}"
wait_job_state "$MJOB" '^(finished|failed)' 200 >/dev/null || bad "multi-process GPU job did not finish"
if [ "$(grep -c '^CUDA_OK devices=1' "$MP_OUT")" = "2" ] && \
   [ "$(grep -c 'CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=0=1G' "$MP_OUT")" = "2" ]; then
    ok "both GPU processes in one job initialized CUDA concurrently"
else
    bad "multi-process CUDA output wrong: $(cat "$MP_OUT")"
fi
MPEAK=$(json_field "$MJOB" 'd.get("gpu_max_mb",[0])[0]')
if python3 - "$SINGLE_MB" "$MPEAK" <<'PY' >"$WORK/mpcheck.out" 2>&1
import sys
single, multi = float(sys.argv[1]), float(sys.argv[2])
assert single > 1, "single-process baseline missing"
ratio = multi / single
# Two concurrent CUDA clients on the same job/GPU: peak must be their sum,
# not just one process (ratio ~2). Allow sampling jitter.
if not (1.5 <= ratio <= 2.5):
    raise AssertionError("ratio %.2f (single=%.1f MiB multi=%.1f MiB)"
                         % (ratio, single, multi))
print("OK")
PY
then
    ok "multi-process job peak is the SUM of both process usages (single=$SINGLE_MB MiB, multi=$MPEAK MiB)"
else
    bad "multi-process GPU memory aggregation wrong: $(cat "$WORK/mpcheck.out")"
fi
[ "$(json_field "$MJOB" 'd.get("gpu_over")')" = "False" ] \
    && ok "multi-process job stays under its 1G request (gpu_over=false)" \
    || bad "multi-process job unexpectedly flagged gpu_over"
wait_devices_gone "$MGRP" && ok "multi-process job cleanup removes devices/$MGRP" \
    || bad "multi-process devices cgroup left behind"

hdr "SQLite crash recovery: RUNNING + PAUSED GPU jobs, rule preservation, stale groups"
RJOB=$("$C" -g "0=512M" "$PROBE" cuda 64 20 2>&1 \
        | sed -n 's/^New JobID: //p' | head -1)
[ -n "$RJOB" ] && JOB_IDS="$JOB_IDS $RJOB"
wait_job_state "$RJOB" '^running' 80 >/dev/null \
    && ok "crash-recovery RUNNING GPU job $RJOB started" \
    || bad "crash test running job failed"
RPID=$(wait_job_pid "$RJOB")
RGRP="LOCALTASKER_${RJOB}_${RPID}"
RDEV="/sys/fs/cgroup/devices/$RGRP"
R_before=$(rule_line_count "$RGRP" deny)

PJOB=$("$C" -g "0=64M" sleep 30 2>&1 | sed -n 's/^New JobID: //p' | head -1)
[ -n "$PJOB" ] && JOB_IDS="$JOB_IDS $PJOB"
wait_job_state "$PJOB" '^running' 80 >/dev/null || true
sleep 0.4
"$C" --pause "$PJOB" >/dev/null 2>&1
wait_job_state "$PJOB" '^pause' 80 >/dev/null || bad "crash test pause failed"
PPID2=$(wait_job_pid "$PJOB")
PGRP="LOCALTASKER_${PJOB}_${PPID2}"
P_before=$(rule_line_count "$PGRP" deny)
[ -d "/sys/fs/cgroup/devices/$PGRP" ] \
    && ok "paused GPU job keeps its devices cgroup before crash" \
    || bad "paused devices cgroup missing"
QJOB=$("$C" -g "0=${TOTAL_MIB}M" sleep 2 2>&1 | sed -n 's/^New JobID: //p' | head -1)
[ -n "$QJOB" ] && JOB_IDS="$JOB_IDS $QJOB"
sleep 0.6
[ "$("$C" -s "$QJOB" 2>/dev/null | tr -d '\r\n')" = "queued" ] \
    && ok "queued GPU job $QJOB waits while GPU occupied" \
    || bad "expected queued GPU job, got '$("$C" -s "$QJOB" 2>/dev/null)'"

stop_server_sigkill
[ -d "/proc/$RPID" ] && ok "RUNNING GPU job process survives hub SIGKILL" \
    || bad "GPU job died with hub"
[ -d "$RDEV" ] && grep -qx "$RPID" "$RDEV/cgroup.procs" 2>/dev/null \
    && ok "RUNNING GPU devices cgroup/PID survives hub SIGKILL" \
    || bad "devices cgroup lost on hub SIGKILL"
# Orphaned devices group with a dead PID must be cleaned on next startup.
STALE="LOCALTASKER_999998_999998"
mkdir -p "/sys/fs/cgroup/devices/$STALE"
: > "/sys/fs/cgroup/devices/$STALE/cgroup.procs"
: > "/sys/fs/cgroup/devices/$STALE/devices.deny"

start_server && ok "v1 GPU hub restarted after SIGKILL" \
    || { bad "restart failed"; tail -40 "$LOG"; exit 2; }
for j in "$RJOB" "$PJOB" "$QJOB"; do
    for _ in $(seq 1 150); do
        S=$("$C" -s "$j" 2>/dev/null | tr -d '\r\n')
        case "$j:$S" in
            "$RJOB":running*|"$PJOB":pause*|"$QJOB":queued*) break ;;
        esac
        sleep 0.1
    done
done
[ "$("$C" -s "$RJOB" 2>/dev/null | tr -d '\r\n')" = "running" ] \
    && ok "RUNNING GPU job restored and client reconnected" \
    || bad "RUNNING restore state '$("$C" -s "$RJOB" 2>/dev/null)'"
[ "$("$C" -s "$PJOB" 2>/dev/null | tr -d '\r\n')" = "pause" ] \
    && ok "PAUSED GPU job restored as pause" \
    || bad "PAUSED restore state '$("$C" -s "$PJOB" 2>/dev/null)'"
[ "$("$C" -s "$QJOB" 2>/dev/null | tr -d '\r\n')" = "queued" ] \
    && ok "QUEUED GPU job restored in queue" \
    || bad "QUEUED restore state '$("$C" -s "$QJOB" 2>/dev/null)'"
[ "$(rule_line_count "$RGRP" deny)" = "$R_before" ] \
    && ok "restart preserves existing RUNNING devices rules (no rewrite)" \
    || bad "RUNNING rules rewritten on restart ($R_before -> $(rule_line_count "$RGRP" deny))"
[ "$(rule_line_count "$PGRP" deny)" = "$P_before" ] \
    && ok "restart preserves existing PAUSED devices rules" \
    || bad "PAUSED rules rewritten on restart"
[ ! -d "/sys/fs/cgroup/devices/$STALE" ] \
    && ok "gpu_cgroups_cleanup_all removes stale dead devices cgroup" \
    || bad "stale dead devices cgroup survived restart"
python3 "$WORK/rule_check.py" cpu \
    "$RULES/$RGRP.deny.log" "$RULES/$RGRP.allow.log" "" >/dev/null 2>&1 \
    && bad "restored GPU rules degraded to CPU policy" \
    || ok "restored RUNNING GPU job keeps its GPU-specific rule set"
for j in "$RJOB" "$PJOB"; do
    ACC=$(python3 - "$DB" "$j" <<'PY'
import sqlite3, sys
c = sqlite3.connect(sys.argv[1], timeout=5)
r = c.execute("SELECT gpu_alloc_mem FROM GpuJobs WHERE jobid=?", (int(sys.argv[2]),)).fetchone()
print(r[0] if r else "")
PY
)
    [ -n "$ACC" ] && [ "$ACC" != "0" ] \
        && ok "job $j GPU allocation restored ($ACC bytes)" \
        || bad "job $j GPU row missing allocation after restart"
done
"$C" --cont "$PJOB" >/dev/null 2>&1
wait_job_state "$PJOB" '^running' 120 >/dev/null || bad "restored pause did not resume"
for j in "$RJOB" "$PJOB"; do "$C" -k "$j" >/dev/null 2>&1 || true; done
wait_job_state "$RJOB" '^(finished|failed)' 150 >/dev/null || true
wait_job_state "$PJOB" '^(finished|failed)' 150 >/dev/null || true
wait_job_state "$QJOB" '^(finished|failed)' 200 >/dev/null || true
wait_devices_gone "$RGRP" && wait_devices_gone "$PGRP" \
    && ok "crash-recovered GPU job devices cgroups removed on finish" \
    || bad "restored GPU job devices cgroup left behind"
LIST=$("$C" -l 2>&1 | head -1)
echo "$LIST" | grep -q 'GPU: \[0%\]' \
    && ok "GPU usage returns to 0% after recovery ($LIST)" \
    || bad "GPU usage not released: $LIST"

hdr "result"
echo "  pass=$PASS fail=$FAIL skip=$SKIP"
if [ "$FAIL" -gt 0 ]; then
    echo "FAILED: see $WORK/gpu-v1-selftest.log"
    exit 1
fi
echo "ALL GPU V1 SELFTESTS PASSED"
exit 0
