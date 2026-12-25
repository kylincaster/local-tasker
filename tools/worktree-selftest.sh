#!/bin/bash
# work-tree tag isolation selftest — debug build, non-root.
#
#   ./tools/worktree-selftest.sh              # build if needed, run, stop
#   KEEP=1 ./tools/worktree-selftest.sh       # leave the server running
#
# Covers:
#   * default -l shows every job (tagged and untagged), no config filter
#   * explicit --work-tree filtering
#   * the '#' marker for tagged jobs (default, tab and JSON/info views)
#   * operation permission: pause/cont/requeue/remove/kill
#   * standalone --unlock-tag tag removal with a configured credential and the
#     default user:<name> credential
#   * SQLite stores each job's work-tree tag
#   * untagged historical jobs remain operable without any tag
#   * bulk operations (-T, -C) cannot bypass the boundary
#   * --clear-finished-jobs prompts for own tagged jobs; "no" still clears
#     untagged jobs, "yes" clears own tagged jobs too, and root never prompts
#   * tagged jobs survive a server restart (SQLite column)
#   * root privilege when the script itself runs as root

set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 1

C=$REPO/local-tasker-debug
H=$REPO/local-taskerhub-debug
WORK=$(mktemp -d /tmp/opencode/lt-worktree-test.XXXXXX)
RUNDIR=$WORK/run
SOCK=$WORK/socket-lt.worktree
export LT_SOCKET="$SOCK"
PASS=0
FAIL=0
SKIP=0

ok()   { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
skip() { SKIP=$((SKIP+1)); printf '  skip  %s\n' "$1"; }
hdr()  { printf '\n%s\n' "$1"; }

has() { case "$1" in *"$2"*) return 0;; *) return 1;; esac; }

server_pid() { pgrep -f "local-taskerhub-debug --daemon --config $RUNDIR/config.ini" | head -1; }
stop_server() {
  local p; p=$(server_pid)
  [ -n "$p" ] && kill "$p" 2>/dev/null
  for _ in $(seq 1 20); do [ -n "$(server_pid)" ] || break; sleep 0.1; done
  rm -f "$SOCK"
}

write_config() {
  local cred_line="${1:-}"
  mkdir -p "$RUNDIR"
  cat > "$RUNDIR/config.ini" <<CFG
[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 16
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./local-tasker.db
LT_MAXFINISHED = 1000
LT_MAXCONN = 64

[user:root]
slots = 16
max_wall_time = 604800

[user:$(id -un)]
slots = 16
max_wall_time = 604800
$cred_line
CFG
}

start_server() {
  stop_server
  setsid "$H" --daemon --config "$RUNDIR/config.ini" </dev/null \
      >"$WORK/server.log" 2>&1 &
  for _ in $(seq 1 40); do
    [ -S "$SOCK" ] && return 0
    sleep 0.1
  done
  echo "server failed to start; log:"; tail -10 "$WORK/server.log"; exit 1
}

submit() { # submit <args...>; prints the new job id
  "$C" "$@" 2>&1 | sed -n 's/^New JobID: //p' | head -1
}
state_of() { "$C" -s "$1" 2>/dev/null; }
wait_state() { # wait_state <id> <state> [tries]
  local i
  for i in $(seq 1 "${3:-40}"); do
    [ "$(state_of "$1")" = "$2" ] && return 0
    sleep 0.25
  done
  return 1
}
wait_finished() { # wait_finished <id> [tries]
  local i st
  for i in $(seq 1 "${2:-40}"); do
    st=$(state_of "$1")
    case "$st" in finished|failed) return 0;; esac
    sleep 0.25
  done
  return 1
}
list_has() { "$C" -l 2>/dev/null | grep -qE "$1"; }

# ---------------------------------------------------------------- build
hdr "build"
if [ ! -x "$C" ] || [ ! -x "$H" ] || [ src/worktree.c -nt "$C" ]; then
  make DEBUG=1 -j4 >/dev/null 2>&1 || { echo "debug build failed"; exit 1; }
fi
[ -x "$C" ] && [ -x "$H" ] && ok "debug binaries present" || { bad "debug binaries missing"; exit 1; }

write_config "credential = wtree-secret"
start_server
ok "server started (socket $SOCK)"

cd "$WORK" || exit 1

# ---------------------------------------------------------------- setup jobs
hdr "tagged and untagged jobs"
A=$(submit --work-tree alpha sleep 60)
B=$(submit --work-tree beta sleep 60)
U=$(submit sleep 60)               # historical/untagged style
[ -n "$A" ] && [ -n "$B" ] && [ -n "$U" ] && ok "submitted alpha=$A beta=$B untagged=$U" \
  || { bad "submit failed"; exit 1; }
wait_state "$A" running && wait_state "$B" running && wait_state "$U" running \
  && ok "all three jobs running" || bad "jobs did not start"

# ---------------------------------------------------------------- list
hdr "list: default shows all, '#' marks tagged"
$C -l > "$WORK/list.txt" 2>&1
grep -qE "^${A}#" "$WORK/list.txt" && ok "alpha job marked with #" || bad "alpha # missing"
grep -qE "^${B}#" "$WORK/list.txt" && ok "beta job marked with #" || bad "beta # missing"
grep -qE "^${U}#" "$WORK/list.txt" && bad "untagged job wrongly marked with #" \
  || ok "untagged job has no # marker"
grep -qE "^${U}([^0-9]|$)" "$WORK/list.txt" && ok "default list includes the untagged job" \
  || bad "default list hid the untagged job"
grep -qE "^${A}([^0-9#]|$)" "$WORK/list.txt" && bad "tagged alpha shown without #" \
  || ok "tagged alpha only appears as ${A}#"

$C -l --work-tree alpha > "$WORK/list-alpha.txt" 2>&1
grep -qE "^${A}#" "$WORK/list-alpha.txt" && ok "--work-tree alpha lists alpha" \
  || bad "filtered list misses alpha"
grep -qE "^${B}#|^${U}([^0-9]|$)" "$WORK/list-alpha.txt" \
  && bad "filtered list leaked beta/untagged" || ok "filtered list hides other trees"

$C -M tab --work-tree alpha > "$WORK/tab.txt" 2>&1
grep -qE "^${A}#" "$WORK/tab.txt" && ok "tab export uses the # marker" || bad "tab marker missing"

$C -M json -J "$A" 2>/dev/null | grep -q '"tagged":true' \
  && ok "JSON marks a tagged job" || bad "JSON tagged flag missing"
$C -M json -J "$U" 2>/dev/null | grep -q '"tagged":false' \
  && ok "JSON marks an untagged job" || bad "JSON untagged flag missing"

$C -i "$A" 2>/dev/null | grep -q 'Work tree: Tagged' \
  && ok "info view reports Tagged" || bad "info view misses Tagged"
$C -i "$U" 2>/dev/null | grep -q 'Work tree: Untagged' \
  && ok "info view reports Untagged" || bad "info view misses Untagged"

# The tag is stored in SQLite per job (Jobs while active, Finished afterwards).
python3 - "$RUNDIR/local-tasker.db" "$A" "$B" "$U" <<'PY'
import sqlite3, sys
c = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
def tag(jobid):
    row = c.execute("select work_tree from Jobs where jobid=?", (int(jobid),)).fetchone()
    return "" if row is None else row[0]
ok = tag(sys.argv[2]) == "alpha" and tag(sys.argv[3]) == "beta" and tag(sys.argv[4]) == ""
sys.exit(0 if ok else 1)
PY
[ $? -eq 0 ] && ok "SQLite stores each job's work-tree tag" \
  || bad "SQLite work_tree column wrong"

# ---------------------------------------------------------------- permission
hdr "operation permission (no tag / wrong tag)"
out=$($C --pause "$A" 2>&1)
has "$out" "work-tree protected" && ok "--pause without tag refused" || bad "--pause not refused: $out"
out=$($C --pause "$A" --work-tree beta 2>&1)
has "$out" "work-tree protected" && ok "--pause with wrong tag refused" || bad "--pause wrong tag not refused: $out"
out=$($C --cont "$A" --work-tree beta 2>&1)
has "$out" "work-tree protected" && ok "--cont with wrong tag refused" || bad "--cont wrong tag not refused: $out"
out=$($C --requeue "$A" --work-tree beta 2>&1)
has "$out" "work-tree protected" && ok "--requeue with wrong tag refused" || bad "--requeue wrong tag not refused: $out"
out=$($C -k "$A" 2>&1)
has "$out" "work-tree protected" && ok "-k without tag refused" || bad "-k not refused: $out"
[ "$(state_of "$A")" = running ] && ok "alpha survived the refused operations" \
  || bad "alpha changed state after refused operations ($(state_of "$A"))"

hdr "operation permission (matching tag)"
out=$($C --pause "$A" --work-tree alpha 2>&1)
has "$out" "PAUSE" && ok "--pause with matching tag accepted" || bad "--pause matching failed: $out"
wait_state "$A" pause && ok "alpha is paused" || bad "alpha not paused"
out=$($C --cont "$A" --work-tree alpha 2>&1)
has "$out" "rerun job" && ok "--cont with matching tag accepted" || bad "--cont matching failed: $out"
wait_state "$A" running && ok "alpha resumed" || bad "alpha did not resume"

out=$($C --requeue "$A" --work-tree alpha 2>&1)
has "$out" "requeued" && ok "--requeue with matching tag accepted" || bad "--requeue matching failed: $out"
sleep 0.5
out=$($C --cont "$A" --work-tree alpha 2>&1)
has "$out" "rerun job" && ok "--cont resumes the requeued job" || bad "requeue cont failed: $out"

# remove a tagged queued job
D=$(submit --work-tree alpha -d -D "$A" sleep 1)
[ -n "$D" ] && ok "queued dependent job $D submitted" || bad "dependent submit failed"
out=$($C -r "$D" 2>&1)
has "$out" "work-tree protected" && ok "-r without tag refused" || bad "-r not refused: $out"
out=$($C -r "$D" --work-tree alpha 2>&1)
[ -z "$out" ] && ok "-r with matching tag accepted" || bad "-r matching failed: $out"
[ -z "$(state_of "$D")" ] || has "$(state_of "$D")" "cannot" \
  && ok "removed job is gone" || bad "removed job still present"

# ---------------------------------------------------------------- unlock
hdr "--unlock-tag (standalone tag removal)"
E=$(submit --work-tree beta sleep 60)
wait_state "$E" running && ok "dedicated unlock job $E running" || bad "unlock job did not start"
out=$($C --unlock-tag "$E" 2>&1)
has "$out" "requires your credential" && ok "non-root --unlock-tag without credential refused" \
  || bad "missing credential not refused: $out"
out=$($C --unlock-tag=wrong "$E" 2>&1)
has "$out" "requires this user's credential" && ok "wrong credential refused" \
  || bad "wrong credential accepted: $out"
grep -qE "^${E}#" <($C -l 2>/dev/null) && ok "refused unlock left the tag in place" \
  || bad "refused unlock removed the tag"
out=$($C --unlock-tag=wtree-secret --pause "$E" 2>&1)
has "$out" "standalone command" && ok "--unlock-tag refuses to combine with --pause" \
  || bad "combined unlock+pause not refused: $out"
out=$($C --show-credential 2>&1)
has "$out" "wtree-secret" && ok "--show-credential prints the configured credential" \
  || bad "--show-credential wrong: $out"
out=$($C --unlock-tag=wtree-secret "$E" 2>&1)
has "$out" "Removed work-tree tag" && ok "configured credential removed the tag" \
  || bad "valid credential failed: $out"
$C -l | grep -qE "^${E}#" && bad "tagged marker still present after unlock" \
  || ok "job is untagged after --unlock-tag"
out=$($C --pause "$E" 2>&1)
has "$out" "[$E]" && ok "operations work normally after the tag is removed" \
  || bad "post-unlock pause failed: $out"
out=$($C --cont "$E" 2>&1)
has "$out" "rerun job" && ok "post-unlock --cont also works without a tag" \
  || bad "post-unlock cont failed: $out"
# Tag removal must be persisted: the Jobs row keeps an empty work_tree.
python3 - "$RUNDIR/local-tasker.db" "$E" <<'PY'
import sqlite3, sys
c = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
row = c.execute("select work_tree from Jobs where jobid=?", (int(sys.argv[2]),)).fetchone()
sys.exit(0 if row is not None and row[0] == "" else 1)
PY
[ $? -eq 0 ] && ok "SQLite work_tree cleared for the unlocked job" \
  || bad "SQLite work_tree not cleared"

# ---------------------------------------------------------------- untagged
hdr "untagged jobs stay operable (compatibility)"
out=$($C --pause "$U" 2>&1)
has "$out" "[$U]" && ok "untagged --pause works without a tag" || bad "untagged pause failed: $out"
out=$($C --cont "$U" 2>&1)
has "$out" "[$U]" && ok "untagged --cont works without a tag" || bad "untagged cont failed: $out"
out=$($C -k "$U" 2>&1)
has "$out" "kill the pid" && ok "untagged -k works without a tag" || bad "untagged kill failed: $out"

# ---------------------------------------------------------------- bulk
hdr "bulk operations cannot bypass the boundary"
printf 'Yes\n' | $C -T >/dev/null 2>&1
wait_finished "$U" && ok "-T without tag killed the untagged job" \
  || bad "untagged job survived -T"
[ "$(state_of "$B")" = running ] && ok "-T without tag left the tagged job running" \
  || bad "-T killed a tagged job without permission ($(state_of "$B"))"

# Make a tagged job finished too, so -C can prove it respects the boundary.
$C -k "$A" --work-tree alpha >/dev/null 2>&1
wait_finished "$A" && ok "tagged alpha killed with its own tag" || bad "alpha did not finish"
$C -C >/dev/null 2>&1
sleep 0.5
$C -M json -J "$U" 2>/dev/null | grep -q "\"jobid\":${U}[,}]" \
  && bad "-C without tag did not clear the untagged job" \
  || ok "-C without tag cleared the untagged finished job"
$C -M json -J "$A" 2>/dev/null | grep -q "\"jobid\":${A}[,}]" \
  && ok "-C without tag kept the tagged finished job" \
  || bad "-C without tag cleared a tagged finished job"
$C -C --work-tree alpha >/dev/null 2>&1
sleep 0.5
$C -M json -J "$A" 2>/dev/null | grep -q "\"jobid\":${A}[,}]" \
  && bad "-C with matching tag did not clear alpha" \
  || ok "-C with matching tag cleared the tagged finished job"

# ---------------------------------------------------------------- clear-finished-jobs
hdr "--clear-finished-jobs (separate action)"
X=$(submit bash -c 'true')
Y=$(submit --work-tree alpha bash -c 'true')
wait_finished "$X" 20 && wait_finished "$Y" 20 \
  && ok "clear-finished setup jobs $X/$Y finished" || bad "setup jobs did not finish"
out=$(printf 'no\n' | $C --clear-finished-jobs 2>&1)
has "$out" "work-tree tagged" && has "$out" "yes/no" \
  && ok "tagged jobs trigger a yes/no prompt" \
  || bad "--clear-finished-jobs did not prompt: $out"
has "$out" "Cleared 1 finished job(s)." \
  && ok "answering no still clears untagged jobs" \
  || bad "no-answer deleted count wrong: $out"
$C -M json -J "$X" 2>/dev/null | grep -q "\"jobid\":${X}[,}]" \
  && bad "untagged job survived no answer" \
  || ok "untagged job $X removed on no"
$C -M json -J "$Y" 2>/dev/null | grep -q "\"jobid\":${Y}[,}]" \
  && ok "tagged job $Y kept on no" || bad "tagged job removed on no"

Z=$(submit bash -c 'true')
wait_finished "$Z" 20 && ok "second untagged job $Z finished" \
  || bad "second setup job did not finish"
out=$(printf 'yes\n' | $C --clear-finished-jobs 2>&1)
has "$out" "Cleared 2 finished job(s)." \
  && ok "answering yes clears own tagged and untagged jobs" \
  || bad "yes-answer deleted count wrong: $out"
if $C -M json -J "$Y" 2>/dev/null | grep -q "\"jobid\":${Y}[,}]" \
   || $C -M json -J "$Z" 2>/dev/null | grep -q "\"jobid\":${Z}[,}]"; then
  bad "jobs survived yes answer"
else
  ok "own tagged and untagged finished jobs removed on yes"
fi

# ---------------------------------------------------------------- persistence
hdr "persistence across restart"
P=$(submit --work-tree alpha bash -c 'true')
wait_state "$P" finished 20 && ok "short tagged job $P finished" || bad "job $P did not finish"
stop_server
start_server
$C -l > "$WORK/list-restart.txt" 2>&1
grep -qE "^${P}#" "$WORK/list-restart.txt" && ok "tag survived the restart (${P}#)" \
  || bad "tag lost after restart"
grep -qE "^${B}#" "$WORK/list-restart.txt" && ok "running tagged job survived the restart" \
  || bad "running tagged job missing after restart"

# --unlock-tag also works on a finished job, and updates the Finished table.
out=$($C --unlock-tag=wtree-secret "$P" 2>&1)
has "$out" "Removed work-tree tag" && ok "unlock works on a finished job" \
  || bad "finished-job unlock failed: $out"
$C -l | grep -qE "^${P}#" && bad "finished job still marked after unlock" \
  || ok "finished job is untagged after unlock"
python3 - "$RUNDIR/local-tasker.db" "$P" <<'PY'
import sqlite3, sys
c = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
row = c.execute("select work_tree from Finished where jobid=?", (int(sys.argv[2]),)).fetchone()
sys.exit(0 if row is not None and row[0] == "" else 1)
PY
[ $? -eq 0 ] && ok "SQLite Finished.work_tree cleared" \
  || bad "SQLite Finished.work_tree not cleared"

# ---------------------------------------------------------------- defaults
hdr "auto-generated credential (no config entry)"
stop_server
rm -rf "$RUNDIR"; mkdir -p "$RUNDIR"
write_config ""
start_server
out=$($C --show-credential 2>&1)
has "$out" "user:$(id -un)" && ok "default credential is user:<name>" \
  || bad "default credential wrong: $out"
Q=$(submit --work-tree gamma sleep 60)
wait_state "$Q" running && ok "tagged job after restart" || bad "tagged job did not run"
out=$($C --unlock-tag="user:$(id -un)" "$Q" 2>&1)
has "$out" "Removed work-tree tag" && ok "default credential removes the tag" \
  || bad "default credential failed: $out"
out=$($C --pause "$Q" 2>&1)
has "$out" "[$Q]" && ok "job is operable after the default-credential unlock" \
  || bad "post-default-unlock operation failed: $out"

# ---------------------------------------------------------------- root
hdr "root privilege"
if [ "$(id -u)" -eq 0 ]; then
  R=$(submit --work-tree delta sleep 60)
  wait_state "$R" running && ok "root test job $R running" || bad "root test job missing"
  G1=$(submit bash -c 'true')
  G2=$(submit --work-tree beta bash -c 'true')
  wait_finished "$G1" 20 && wait_finished "$G2" 20 \
    && ok "root clear-finished setup jobs finished" || bad "root setup jobs did not finish"
  out=$($C --clear-finished-jobs </dev/null 2>&1)
  ! has "$out" "yes/no" && has "$out" "Cleared" \
    && ok "root --clear-finished-jobs deletes without prompting" \
    || bad "root clear-finished behaved unexpectedly: $out"
  if $C -M json -J "$G1" 2>/dev/null | grep -q "\"jobid\":${G1}[,}]" \
     || $C -M json -J "$G2" 2>/dev/null | grep -q "\"jobid\":${G2}[,}]"; then
    bad "root clear-finished left jobs behind"
  else
    ok "root removed tagged and untagged finished jobs"
  fi

  out=$($C --unlock-tag "$R" 2>&1)
  has "$out" "Removed work-tree tag" && ok "root --unlock-tag needs no credential" \
    || bad "root unlock failed: $out"
  out=$($C --pause "$R" 2>&1)
  has "$out" "[$R]" && ok "root can operate the job after removing its tag" \
    || bad "root operation after unlock failed: $out"
else
  skip "root privilege (rerun as root to exercise it)"
fi

# ---------------------------------------------------------------- teardown
hdr "result"
echo "  pass=$PASS  fail=$FAIL  skip=$SKIP"
cd /
if [ "${KEEP:-0}" = "1" ]; then
  echo "  server left running (KEEP=1): $SOCK"
else
  stop_server
  rm -rf "$WORK"
  echo "  server stopped"
fi
[ "$FAIL" -eq 0 ] || exit 1
