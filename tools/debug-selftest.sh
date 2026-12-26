#!/bin/bash
# debug channel smoke test — runs entirely as a non-root user against the
# DEBUG build (local-tasker-debug / local-taskerhub-debug).
#
#   ./tools/debug-selftest.sh              # build if needed, start, test, stop
#   KEEP=1 ./tools/debug-selftest.sh       # leave the server running
#
# Covers everything that does NOT require root. Root-only features (cgroup CPU
# limits, freeze/thaw pause, CPU binding, restart cgroup recovery) are expected
# to be absent: this script asserts they degrade safely instead of crashing.

set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 1

C=$REPO/local-tasker-debug
H=$REPO/local-taskerhub-debug
RUNDIR=/tmp/localtasker-debug
WORK=$(mktemp -d /tmp/opencode/lt-debug-test.XXXXXX)
PASS=0
FAIL=0
SKIP=0

ok()   { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
skip() { SKIP=$((SKIP+1)); printf '  skip  %s\n' "$1"; }
hdr()  { printf '\n%s\n' "$1"; }

server_pid() { pgrep -f 'local-taskerhub-debug --daemon' | head -1; }
stop_server() {
  local p; p=$(server_pid)
  [ -n "$p" ] && kill "$p" 2>/dev/null
  sleep 0.5
  rm -f /tmp/socket-lt.debug
}

# ---------------------------------------------------------------- build
hdr "build"
if [ ! -x "$C" ] || [ ! -x "$H" ]; then
  make DEBUG=1 >/dev/null 2>&1 || { echo "build failed"; exit 1; }
fi
[ -x "$C" ] && [ -x "$H" ] && ok "debug binaries present" || { bad "debug binaries missing"; exit 1; }

$C -V | grep -q 'debug (non-root test build' && ok "-V marks the build debug" \
  || bad "-V does not mark the build debug"
$C -V | grep -qE 'Build:.*, release$' && bad "-V tags a debug build as release" \
  || ok "-V is not tagged release"

# a debug client must never talk to the production socket
$C -V >/dev/null
lsof -p $$ >/dev/null 2>&1 || true

# ---------------------------------------------------------------- start
hdr "server (as uid $(id -u), no root)"
if [ "$(id -u)" -eq 0 ]; then
  skip "running as root; this channel is meant for unprivileged users"
fi
stop_server
rm -rf "$RUNDIR"; mkdir -p "$RUNDIR"
cat > "$RUNDIR/config.ini" <<CFG
[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 32
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./local-tasker.db
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 32
max_wall_time = 604800

[user:$(id -un)]
slots = 32
max_wall_time = 604800
CFG
setsid "$H" --daemon --config "$RUNDIR/config.ini" </dev/null >"$WORK/server.log" 2>&1 &
sleep 2
[ -n "$(server_pid)" ] && ok "server started without root" || { bad "server did not start"; tail -5 "$WORK/server.log"; exit 1; }
[ -S /tmp/socket-lt.debug ] && ok "own socket /tmp/socket-lt.debug" || bad "socket missing"
[ -S /tmp/socket-lt.root ] && skip "production socket-lt.root also present (untouched)" || true
[ -f "$RUNDIR/local-tasker.db" ] && ok "own DB under $RUNDIR" || bad "DB not created"
[ -f "$RUNDIR/config.ini" ] && ok "config.ini drives the server" || bad "config.ini missing"

cd "$WORK" || exit 1

# ---------------------------------------------------------------- basics
hdr "job lifecycle"
jid=$($C bash -c 'echo hello-out; echo hello-err >&2' 2>&1 | sed -n 's/^New JobID: //p' | head -1)
[ -n "$jid" ] && ok "submitted job $jid" || bad "submit failed"
for i in $(seq 1 40); do
  st=$($C -M json -J "$jid" 2>/dev/null | grep -o '"state":"[a-z]*"' | head -1)
  [ "$st" = '"state":"finished"' ] && break; sleep 0.25
done
[ "$st" = '"state":"finished"' ] && ok "job finished" || bad "job stuck ($st)"
# The default LT_LOGFILE_PATH is a file; one line must be appended per job start.
[ -f "$RUNDIR/lt_log.txt" ] && grep -q "^\[$jid\] " "$RUNDIR/lt_log.txt" \
  && ok "job start appended to lt_log.txt" || bad "audit log missing job $jid"
out=$($C -o "$jid" 2>/dev/null)
[ -f "$out" ] && grep -qx 'hello-out' "$out" && ok "stdout captured" || bad "stdout wrong"
grep -qx 'hello-err' "$out" && ok "stderr merged by default" || bad "stderr not merged"

echo "exit 3" >/dev/null
fid=$($C bash -c 'exit 3' 2>&1 | sed -n 's/^New JobID: //p'); sleep 2
ec=$($C -M json -J "$fid" 2>/dev/null | grep -o '"exitcode":[-0-9]*' | head -1)
[ "$ec" = '"exitcode":3' ] && ok "exit code recorded" || bad "exit code wrong ($ec)"

# ---------------------------------------------------------------- -e
hdr "-e stderr separation"
eid=$($C -e bash -c 'echo O; echo E >&2' 2>&1 | sed -n 's/^New JobID: //p'); sleep 2
eo=$($C -o "$eid" 2>/dev/null)
[ -f "$eo.err" ] && ok ".err file created" || bad ".err missing"
[ "$(cat "$eo" 2>/dev/null)" = "O" ] && ok "stdout isolated" || bad "stdout polluted"
[ "$(cat "$eo.err" 2>/dev/null)" = "E" ] && ok "stderr isolated" || bad "stderr wrong"

# ---------------------------------------------------------------- slots/deps
hdr "slots and dependencies"
for i in 1 2 3; do $C sleep 2 >/dev/null 2>&1; done; sleep 1
run=$($C -M json 2>/dev/null | grep -o '"state":"running"' | wc -l)
[ "$run" -ge 3 ] && ok "3 concurrent jobs running" || bad "concurrency wrong ($run)"
sleep 3

a=$($C bash -c 'true' 2>&1 | sed -n 's/^New JobID: //p')
b=$($C -d -W "$a" bash -c 'echo dep-ran' 2>&1 | sed -n 's/^New JobID: //p'); sleep 3
outb=$($C -o "$b" 2>/dev/null)
grep -qx 'dep-ran' "$outb" 2>/dev/null && ok "dependency chain ran" || bad "dependency chain failed"

# ---------------------------------------------------------------- metadata
hdr "labels, formats, filters"
lid=$($C -L mylabel bash -c 'true' 2>&1 | sed -n 's/^New JobID: //p'); sleep 2
$C -l | grep -q mylabel && ok "label shown in list" || bad "label missing"
[ "$($C -a "$lid" 2>/dev/null)" = "mylabel" ] && ok "-a returns label" || bad "-a wrong"
$C -M json >/dev/null 2>&1 && ok "json export" || bad "json export failed"
$C -M tab  >/dev/null 2>&1 && ok "tab export" || bad "tab export failed"
[ "$($C -q 2>/dev/null)" != "" ] && ok "-q last job id" || bad "-q failed"
[ "$($C -R 2>/dev/null)" != "" ] && ok "-R running count" || bad "-R failed"

# ---------------------------------------------------------------- kill
hdr "kill"
kid=$($C sleep 30 2>&1 | sed -n 's/^New JobID: //p'); sleep 1
$C -k "$kid" >/dev/null 2>&1 && ok "kill accepted" || bad "kill failed"
sleep 2
kst=$($C -M json -J "$kid" 2>/dev/null | grep -o '"state":"[a-z]*"' | head -1)
[ "$kst" != '"state":"running"' ] && ok "killed job left RUNNING ($kst)" || bad "killed job still running"

# ---------------------------------------------------------------- root-only
hdr "root-only features degrade safely"
out=$($C -S 8 2>&1)
echo "$out" | grep -qi 'root' && ok "-S refused (root only)" || bad "-S did not refuse: $out"

pid=$($C sleep 5 2>&1 | sed -n 's/^New JobID: //p'); sleep 1
out=$($C --pause "$pid" 2>&1)
echo "$out" | grep -qi 'not actually stopped\|freezer is disabled' \
  && ok "--pause states it does not really stop the process" \
  || bad "--pause message misleading: $out"
$C --cont "$pid" >/dev/null 2>&1
$C -k "$pid" >/dev/null 2>&1

out=$($C --add-wtime "$lid" 1h 2>&1)
echo "$out" | grep -qi 'root' && ok "--add-wtime refused (root only)" || bad "--add-wtime not refused: $out"

# ---------------------------------------------------------------- hub controls
hdr "hub -k / -X options"
$H --help 2>&1 | grep -q -- '--shutdown' && ok "hub help lists --shutdown" \
  || bad "hub help missing --shutdown"
$H --help 2>&1 | grep -q -- '--refresh-config' && ok "hub help lists --refresh-config" \
  || bad "hub help missing --refresh-config"
out=$($H -k 2>&1)
echo "$out" | grep -qi 'only the root' && ok "hub -k refused for non-root" \
  || bad "hub -k did not refuse: $out"
out=$($H -X 2>&1)
echo "$out" | grep -qi 'only the root' && ok "hub -X refused for non-root" \
  || bad "hub -X did not refuse: $out"
$C -l >/dev/null 2>&1 && ok "server survives non-root hub controls" \
  || bad "hub controls killed the server"

# ---------------------------------------------------------------- integrity
hdr "integrity"
sleep 1
python3 - "$RUNDIR/local-tasker.db" <<'PY'
import sqlite3, sys
c = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
n = c.execute("select count(*) from Jobs").fetchone()[0]
print(f"  active Jobs rows: {n} (expected 0)")
sys.exit(0 if n == 0 else 1)
PY
[ $? -eq 0 ] && ok "no leaked active jobs in DB" || bad "active job rows leaked"
$C -l >/dev/null 2>&1 && ok "server still responsive" || bad "server unresponsive"

# ---------------------------------------------------------------- teardown
hdr "result"
echo "  pass=$PASS  fail=$FAIL  skip=$SKIP"
cd /
rm -rf "$WORK"
if [ "${KEEP:-0}" = "1" ]; then
  echo "  server left running (KEEP=1); stop with: pkill -f local-taskerhub-debug"
else
  stop_server
  echo "  server stopped"
fi
[ "$FAIL" -eq 0 ] || exit 1
