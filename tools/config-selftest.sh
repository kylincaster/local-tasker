#!/bin/bash
# config.ini validation suite: every documented rule, including failures.
# Every documented rule, including the failure paths.
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
H=$REPO/local-taskerhub-debug
W=$(mktemp -d /tmp/opencode/lt-cfg-XXXXXX)
PASS=0; FAIL=0
ok(){ PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad(){ FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
hdr(){ printf '\n\033[1m%s\033[0m\n' "$1"; }

rm -rf "$W"; mkdir -p "$W"; cd "$W" || exit 1

BASE='[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 16
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 10
max_wall_time = 604800
'

# run the hub for a moment and capture startup output; returns exit status
startcfg(){ # $1 = config file, $2 = out file
  ( cd "$W" && timeout 3 "$H" --daemon --config "$1" ) >"$2" 2>&1
  return 0
}
expect_ok(){ # $1 name, $2 cfg content, $3.. grep patterns
  local name=$1 body=$2; shift 2
  printf '%s' "$body" > c.ini
  startcfg c.ini out.txt
  local missing=""
  for pat in "$@"; do grep -q -- "$pat" out.txt || missing="$missing [$pat]"; done
  if [ -z "$missing" ]; then ok "$name"; else bad "$name — missing:$missing"; sed -n '1,12p' out.txt; fi
}
expect_fail(){ # $1 name, $2 cfg content, $3 expected message substring
  local name=$1 body=$2 want=$3
  printf '%s' "$body" > c.ini
  startcfg c.ini out.txt
  if grep -q -- "$want" out.txt; then ok "$name"; else bad "$name — expected '$want'"; sed -n '1,8p' out.txt; fi
}

hdr "valid configuration"
expect_ok "minimal valid config loads" "$BASE" "LT_SLOTS" "16" "root" "Start main server loops"

hdr "inheritance"
expect_ok "user omitting max_wall_time inherits root" "$BASE
[user:alice]
slots = 5
" "alice" "5 / 604800"

expect_ok "user omitting everything inherits root slots too" "$BASE
[user:bob]
" "bob" "10 / 604800"

expect_ok "explicit user values are used" "$BASE
[user:carol]
slots = 7
max_wall_time = 1200
" "carol" "7 / 1200"

hdr "global cap clamping"
expect_ok "user slots above LT_SLOTS is clamped" "[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 4
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 4
[user:dave]
slots = 99
max_wall_time = 100
" "clamped" "dave" "4 / 100"

expect_ok "user max_wall_time above global is clamped" "[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 16
LT_MAX_WALL_TIME = 3600
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 10
max_wall_time = 3600
[user:erin]
slots = 2
max_wall_time = 999999
" "erin" "2 / 3600"

hdr "required sections and keys"
expect_fail "missing [global] is fatal" "[user:root]
slots = 10
" "missing required key 'LT_SLOTS'"

expect_fail "missing [user:root] is fatal" "$(printf '%s' "$BASE" | sed '/\[user:root\]/,$d')" "missing required section"

expect_fail "missing LT_SLOTS is fatal" "$(printf '%s' "$BASE" | grep -v '^LT_SLOTS')" "missing required key 'LT_SLOTS'"

expect_fail "missing LT_SERVICE_NAME is fatal" "$(printf '%s' "$BASE" | grep -v '^LT_SERVICE_NAME')" "missing required key 'LT_SERVICE_NAME'"

expect_fail "empty LT_SERVICE_NAME is fatal" "$(printf '%s' "$BASE" | sed 's/^LT_SERVICE_NAME = .*/LT_SERVICE_NAME =/')" "LT_SERVICE_NAME must not be empty"

expect_fail "missing LT_SQLITE_PATH is fatal" "$(printf '%s' "$BASE" | grep -v '^LT_SQLITE_PATH')" "missing required key 'LT_SQLITE_PATH'"

expect_fail "missing LT_MAXCONN is fatal" "$(printf '%s' "$BASE" | grep -v '^LT_MAXCONN')" "missing required key 'LT_MAXCONN'"

hdr "malformed input"
expect_fail "unknown key in [global]" "$BASE
LT_BOGUS = 1
" "unknown key 'LT_BOGUS'"

expect_fail "user section for unknown system user is skipped" "$BASE
[user:root2]
slots = 1
" "not found on system, skipping"

expect_fail "malformed section header" "$BASE
[global
LT_SLOTS = 1
" "section header missing"

expect_fail "line without '='" "$BASE
this is not a key value line
" "expected 'key = value'"

expect_fail "non-numeric value" "$BASE
[user:x]
slots = abc
" "must be a positive integer"

expect_fail "negative value" "$BASE
[user:x]
slots = -5
" "must be a positive integer"

expect_fail "zero value" "$BASE
[user:x]
slots = 0
" "must be a positive integer"

expect_fail "global key misplaced in [user:*]" "$BASE
LT_RSS_INTERVAL = 5
" "belongs to \[global\]"

expect_fail "LT_SLOTS above hard limit" "$(printf '%s' "$BASE" | sed 's/^LT_SLOTS = 16/LT_SLOTS = 99999/')" "exceeds the hard limit"

printf '%s' "$BASE" > ok.ini
( cd "$W" && timeout 3 "$H" --daemon --config /nonexistent/x.ini ) >out3.txt 2>&1
grep -q 'cannot read config file' out3.txt && ok "unreadable config path is fatal" \
  || { bad "unreadable config path not reported"; head -3 out3.txt; }

hdr "inline comments"
expect_ok "trailing # comment after whitespace is a comment" "[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 16   # how many jobs at once
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 10   # root quota
" "LT_SLOTS" "16" "root"

expect_ok "trailing ; comment is a comment" "[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 4
LT_MAX_WALL_TIME = 604800  ; seven days
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 4
" "LT_SLOTS" "4"

expect_fail "a '#' without whitespace is part of the value" "[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 16#x
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 10
" "must be a positive integer"

hdr "comments and whitespace"
expect_ok "comments and blank lines ignored" "# leading comment
; semicolon comment

[global]
LT_SERVICE_NAME = intel_laptop
# inline sections
LT_SLOTS = 16
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 10
max_wall_time = 604800
" "Start main server loops"

expect_ok "keys and values tolerate spaces" "[global]
LT_SERVICE_NAME = intel_laptop
  LT_SLOTS   =   16
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
  slots   =   10
max_wall_time = 604800
" "LT_SLOTS" "16"

hdr "log file path and relative path resolution"
mkdir -p "$W/sub"
printf '%s' "$BASE" | sed 's|LT_LOGFILE_PATH = ./lt_log.txt|LT_LOGFILE_PATH = ./nested/lt_log.txt|' > "$W/sub/c.ini"
rm -rf "$W/sub/nested"
startcfg "$W/sub/c.ini" out2.txt
if [ -d "$W/sub/nested" ]; then
  ok "relative LT_LOGFILE_PATH creates its parent beside the config"
else
  bad "relative path not resolved against config dir"; sed -n '1,10p' out2.txt
fi
grep -q 'LT_LOGFILE_PATH = ./nested/lt_log.txt' out2.txt \
  && ok "log file path shown in config dump" || bad "config dump missing log file path"

# Directories are no longer valid log paths: they silently dropped every job line.
mkdir -p "$W/dirlog"
printf '%s' "$BASE" | sed 's|LT_LOGFILE_PATH = ./lt_log.txt|LT_LOGFILE_PATH = ./dirlog|' > c.ini
startcfg c.ini out3.txt
grep -q 'must name a file, not a directory' out3.txt \
  && ok "LT_LOGFILE_PATH rejects a directory" || bad "directory was accepted"

hdr "runtime user reload"
# Verify the config module directly: reorder/add/edit user sections, keep
# globals fixed, reject removal and malformed files without killing the server.
cat > reload_test.c <<'C'
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "config.h"

static void write_cfg(const char *path, const char *body) {
  FILE *f = fopen(path, "w");
  assert(f != NULL);
  fputs(body, f);
  fclose(f);
}

static void write_glob(const char *path, const char *head, const char *body) {
  char buf[2048];
  snprintf(buf, sizeof(buf), "%s%s", head, body);
  write_cfg(path, buf);
}

int main(int argc, char **argv) {
  char path[512];
  char err[512];
  const struct UserLimit *u;
  int i, bin_at = -1, root_at = -1;

  assert(argc == 2);
  assert(mkdir(argv[1], 0755) == 0 || access(argv[1], F_OK) == 0);
  snprintf(path, sizeof(path), "%s/config.ini", argv[1]);
  const char *glob = "[global]\n"
    "LT_SERVICE_NAME = intel_laptop\n"
    "LT_SLOTS = 16\n"
    "LT_MAX_WALL_TIME = 604800\n"
    "LT_FIRST_JOBID = 1000\n"
    "LT_LOGFILE_PATH = ./lt_log.txt\n"
    "LT_SQLITE_PATH = ./db.sqlite\n"
    "LT_MAXFINISHED = 1000\n"
    "LT_MAXCONN = 128\n\n";

  write_glob(path, glob,
    "[user:root]\nslots = 10\n"
    "[user:daemon]\nslots = 2\n"
    "[user:bin]\nslots = 3\n");
  assert(config_load(path) == 0);
  assert(config_global()->slots == 16);

  /* Reordered, edited, new user, and a changed GLOBAL value (must be ignored). */
  write_glob(path, glob,
    "[user:bin]\nslots = 7\n"
    "[user:root]\nslots = 10\n"
    "[user:sys]\nslots = 1\n"
    "[user:daemon]\nslots = 5\n");
  assert(config_reload_users(err, sizeof(err)) == 0);
  assert(config_global()->slots == 16);
  assert(config_user_limit("daemon")->slots == 5);
  assert(config_user_limit("bin")->slots == 7);
  assert(config_user_limit("sys") != NULL);
  for (i = 0; i < config_user_limit_count(); i++) {
    u = config_user_limit_at(i);
    if (!strcmp(u->name, "bin")) bin_at = i;
    if (!strcmp(u->name, "root")) root_at = i;
  }
  assert(bin_at >= 0 && root_at >= 0 && bin_at < root_at);

  /* Removing a configured user is rejected with unchanged state. */
  write_glob(path, glob,
    "[user:root]\nslots = 10\n"
    "[user:daemon]\nslots = 5\n"
    "[user:bin]\nslots = 7\n");
  assert(config_reload_users(err, sizeof(err)) != 0);
  assert(strstr(err, "sys") != NULL);
  assert(config_user_limit("sys") != NULL);
  assert(config_global()->slots == 16);

  /* Malformed file is reported, not fatal; nothing changes. */
  write_glob(path, glob, "BOGUS_KEY = 1\n\n[user:root]\nslots = 10\n");
  assert(config_reload_users(err, sizeof(err)) != 0);
  assert(err[0] != '\0');
  assert(config_user_limit("sys") != NULL);
  assert(config_global()->slots == 16);
  puts("ok");
  return 0;
}
C
if cc -std=gnu11 -I"$REPO/src" -I"$REPO" reload_test.c "$REPO/obj-debug/config.o" \
     "$REPO/obj-debug/worktree.o" \
     -o reload_test 2>reload_compile.log && [ "$(./reload_test "$W/reload")" = "ok" ]; then
  ok "reload: reorder/add/edit applied, globals fixed, removal/malformed rejected"
else
  bad "runtime user reload harness failed"
  cat reload_compile.log
fi

hdr "result"
echo "  pass=$PASS fail=$FAIL"
cd /; rm -rf "$W"
[ "$FAIL" -eq 0 ] || exit 1
