#!/bin/bash
# Resource-monitor selftest (cgroups v1 code paths).
#
# The real server needs root and writable cgroup controllers. When those are
# not available this script runs the release v1 binary as uid 0 inside a user
# namespace and mounts a tmpfs over /sys/fs/cgroup. A small emulator creates
# the files a real cgroup kernel would auto-create and feeds deterministic
# cpuacct/memory values. That exercises the production paths (controller
# detection, attach ordering, cpuacct/memory parsing, sampling, SQLite
# persistence and -i output) without root on the host.
#
# The emulator is NOT a cgroup implementation: it cannot prove that the kernel
# charges every MPI rank to the job cgroup. It proves this code reads and
# reports the controller data correctly. A real root run is still the final
# word (see AGENTS.md).
#
#   ./tools/resource-selftest.sh
#
# Exit status: 0 on pass or when the environment cannot provide user namespaces.
set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 1

if [ "${LT_RESOURCE_INNER:-0}" != "1" ]; then
  if ! unshare -Ur -m -C true >/dev/null 2>&1; then
    echo "resource-selftest: user namespaces are unavailable; skipping"
    exit 0
  fi
  exec unshare -Ur -m -C env LT_RESOURCE_INNER=1 bash "$0" "$@"
fi

PASS=0
FAIL=0
ok()  { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad() { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
hdr() { printf '\n%s\n' "$1"; }

WORK=$(mktemp -d /tmp/opencode/lt-res-XXXXXX)
C=$WORK/local-tasker
H=$WORK/local-taskerhub
SOCK=$WORK/socket
CFG=$WORK/config.ini
DB=$WORK/lt.db
STOP=$WORK/stop
SERVER_PID=

cleanup() {
  touch "$STOP" 2>/dev/null
  [ -n "${SERVER_PID:-}" ] && kill "$SERVER_PID" 2>/dev/null
  [ -n "${EMU_PID:-}" ] && kill "$EMU_PID" 2>/dev/null
  rm -f "$SOCK" 2>/dev/null
}
trap cleanup EXIT INT TERM

hdr "build (release, cgroups v1, no bind)"
make LT_CPU_BIND=0 CGROUP_V2=0 CLIENT="$C" SERVER="$H" >/dev/null 2>&1 \
  && ok "release v1 binaries built" || { bad "build failed"; exit 1; }
"$C" -V | grep -q 'cgroups v1, cpu-bind off' \
  && ok "build variant is v1/no-bind" || bad "unexpected build variant"

hdr "namespace / fake cgroup v1 tree"
mount -t tmpfs tmpfs /sys/fs/cgroup 2>/dev/null \
  || { bad "cannot mount tmpfs over /sys/fs/cgroup"; exit 1; }
mkdir -p /sys/fs/cgroup/{cpu,cpuacct,memory,freezer}
: > /sys/fs/cgroup/cpu/cgroup.procs
: > /sys/fs/cgroup/cpuacct/cgroup.procs
: > /sys/fs/cgroup/cpuacct/cpuacct.usage
: > /sys/fs/cgroup/cpuacct/cpuacct.stat
: > /sys/fs/cgroup/memory/cgroup.procs
printf 'rss 0\n' > /sys/fs/cgroup/memory/memory.stat
: > /sys/fs/cgroup/freezer/cgroup.procs
ok "cpu/cpuacct/memory/freezer mounted"

# Deterministic accounting: 7 s total CPU (5 user + 2 system), RSS 20 MiB.
emulate() {
  while [ ! -f "$STOP" ]; do
    for d in /sys/fs/cgroup/cpu/LOCALTASKER_*; do
      [ -d "$d" ] || continue
      [ -e "$d/cgroup.procs" ] || : > "$d/cgroup.procs"
      [ -e "$d/cpu.cfs_period_us" ] || echo 100000 > "$d/cpu.cfs_period_us"
      [ -e "$d/cpu.cfs_quota_us" ] || echo 100000 > "$d/cpu.cfs_quota_us"
    done
    for d in /sys/fs/cgroup/freezer/LOCALTASKER_*; do
      [ -d "$d" ] || continue
      [ -e "$d/cgroup.procs" ] || : > "$d/cgroup.procs"
      [ -e "$d/freezer.state" ] || echo THAWED > "$d/freezer.state"
    done
    for d in /sys/fs/cgroup/cpuacct/LOCALTASKER_*; do
      [ -d "$d" ] || continue
      [ -e "$d/cgroup.procs" ] || : > "$d/cgroup.procs"
      if [ ! -e "$d/cpuacct.usage" ]; then
        echo 7000000000 > "$d/cpuacct.usage"
        echo 5000000000 > "$d/cpuacct.usage_user"
        echo 2000000000 > "$d/cpuacct.usage_sys"
        printf 'user 500\nsystem 200\n' > "$d/cpuacct.stat"
      fi
    done
    for d in /sys/fs/cgroup/memory/LOCALTASKER_*; do
      [ -d "$d" ] || continue
      [ -e "$d/cgroup.procs" ] || : > "$d/cgroup.procs"
      if [ ! -e "$d/memory.stat" ]; then
        printf 'cache 1048576\nrss 20971520\n' > "$d/memory.stat"
        echo 23068672 > "$d/memory.usage_in_bytes"
      fi
    done
    sleep 0.02
  done
}
emulate &
EMU_PID=$!
ok "cgroup fs emulator started"

cat > "$CFG" <<EOF
[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 8
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = $WORK/lt_log.txt
LT_SQLITE_PATH = $DB
LT_MAXFINISHED = 50
LT_MAXCONN = 64
LT_RSS_INTERVAL = 1

[user:root]
slots = 8
max_wall_time = 604800
EOF

start_server() {
  LT_SOCKET=$SOCK setsid "$H" --daemon --config "$CFG" \
    </dev/null >"$WORK/server.log" 2>&1 &
  SERVER_PID=$!
  for _ in $(seq 1 100); do
    [ -S "$SOCK" ] && return 0
    sleep 0.05
  done
  return 1
}
stop_server() {
  printf 'Yes\n' | LT_SOCKET=$SOCK "$C" -K >/dev/null 2>&1
  for _ in $(seq 1 100); do
    [ -S "$SOCK" ] || break
    sleep 0.05
  done
  wait "$SERVER_PID" 2>/dev/null
  SERVER_PID=
  rm -f "$SOCK"
}

hdr "server / job / -i"
start_server && ok "server started" || { bad "server did not start"; exit 1; }
LT_SOCKET=$SOCK "$C" sleep 5 >/dev/null 2>&1
sleep 1
LIVE=$(LT_SOCKET=$SOCK "$C" -i 1000 2>&1)
echo "$LIVE" | grep -q "RSS: Peak" \
  && ok "live -i samples RSS while running" || bad "no live RSS sample"
LT_SOCKET=$SOCK "$C" -w 1000 >/dev/null 2>&1
sleep 0.3

INFO=$(LT_SOCKET=$SOCK "$C" -i 1000 2>&1)
echo "$INFO" | grep -q "CPU: User 5.000s | Sys 2.000s" \
  && ok "whole-job CPU user/system" || bad "CPU user/system mismatch"
echo "$INFO" | grep -q "Resource: Wall .* | CPU 7.000s" \
  && ok "whole-job CPU total" || bad "CPU total mismatch"
EFF=$(echo "$INFO" | sed -n 's/.*CPU [0-9.]*s (\([0-9.]*\)%).*/\1/p')
awk -v e="$EFF" 'BEGIN{exit !(e>100)}' \
  && ok "CPU efficiency may exceed 100% ($EFF%)" || bad "efficiency wrong ($EFF)"
echo "$INFO" | grep -q "RSS: Peak 20.00 | Avg 20.00 | Current 20.00 MiB" \
  && ok "RSS peak/avg/current from samples" || bad "RSS values mismatch"
echo "$INFO" | grep -q "VIRT: .* MiB" \
  && ok "VIRT sampled and kept for finished job" || bad "VIRT missing"
echo "$INFO" | grep -q "Memory:" \
  && bad "old duplicate Memory line still present" || ok "old Memory line removed"
LT_SOCKET=$SOCK "$C" -l 2>&1 | grep -q "Resource:" \
  && bad "-l output changed" || ok "-l unchanged without -i"

hdr "JSON and persistence"
JSON=$(LT_SOCKET=$SOCK "$C" -M json -J 1000 2>&1)
echo "$JSON" | grep -q '"cpu_total_us":7000000' \
  && ok "JSON cpu_total_us" || bad "JSON cpu_total_us"
echo "$JSON" | grep -q '"rss_peak_kb":20480' \
  && ok "JSON rss_peak_kb" || bad "JSON rss_peak_kb"

stop_server
start_server && ok "server restarted" || bad "restart failed"
INFO2=$(LT_SOCKET=$SOCK "$C" -i 1000 2>&1)
echo "$INFO2" | grep -q "Resource: Wall .* | CPU 7.000s" \
  && ok "CPU stats restored from SQLite" || bad "CPU stats lost"
echo "$INFO2" | grep -q "RSS: Peak 20.00 | Avg 20.00 | Current 20.00 MiB" \
  && ok "RSS stats restored from SQLite" || bad "RSS stats lost"
stop_server

printf '\nresult pass=%d fail=%d\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
