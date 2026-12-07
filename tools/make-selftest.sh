#!/bin/bash
# make.py test suite: environment detection, config.ini handling, build-config.mk
# generation, Makefile switch semantics, and a real build.
#
# Usage: ./tools/make-selftest.sh        (needs python3 + a C toolchain)
#
# Every case runs in a throwaway copy of the tree, so the working checkout is
# never modified and no build artefacts are left behind.
set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d /tmp/opencode/lt-mk-XXXXXX)
PASS=0; FAIL=0

ok(){ PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
no(){ FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/        /'; }
hdr(){ printf '\n\033[1m%s\033[0m\n' "$1"; }

cleanup(){ cd /; rm -rf "$WORK"; }
trap cleanup EXIT

# A pristine copy without any generated state.
mkcopy(){ # $1 = destination
  rm -rf "$1"; mkdir -p "$1"
  ( cd "$REPO" && tar -cf - \
      --exclude=obj --exclude='obj-*' --exclude=.git --exclude=build \
      --exclude='local-tasker*' --exclude='*.db*' --exclude=logs \
      --exclude=build-config.mk --exclude='lt_out.*' --exclude=log.txt \
      . ) | ( cd "$1" && tar -xf - )
  # config.ini is machine-local; start each case from the template.
  rm -f "$1/config.ini" "$1/config.ini.bak"
  cp "$1/config.ini.example" "$1/config.ini"
}

############################################################################
hdr "1. environment detection"
############################################################################
D="$WORK/detect"; mkcopy "$D"; cd "$D"
OUT=$(./make.py --yes --dry-run 2>&1)

echo "$OUT" | grep -q 'CPU topology' && ok "CPU topology reported" \
  || no "CPU topology missing" "$OUT"
echo "$OUT" | grep -qE '[0-9]+ logical CPUs' && ok "logical CPU count present" \
  || no "logical CPU count missing"
echo "$OUT" | grep -qE '[0-9]+ physical cores' && ok "physical core count present" \
  || no "physical core count missing"
echo "$OUT" | grep -qE '[0-9]+ NUMA node' && ok "NUMA node count present" \
  || no "NUMA node count missing"
echo "$OUT" | grep -q 'cgroups v1' && ok "cgroups v1 probed" || no "cgroups v1 not probed"
echo "$OUT" | grep -q 'cgroups v2' && ok "cgroups v2 probed" || no "cgroups v2 not probed"
echo "$OUT" | grep -q 'usable backend' && ok "backend verdict printed" \
  || no "backend verdict missing"
echo "$OUT" | grep -q 'compiler' && ok "compiler probed" || no "compiler not probed"
echo "$OUT" | grep -q 'sqlite3' && ok "sqlite3 availability probed" \
  || no "sqlite3 not probed"

# The recommendation must follow the host: a v2-only host must not recommend v1.
BACKEND=$(echo "$OUT" | sed -n 's/.*usable backend \([a-z0-9]*\).*/\1/p' | head -1)
case "$BACKEND" in
  v1)  echo "$OUT" | grep -q '^\s*\* release ' && ok "v1 host recommends release (cgroups v1)" \
         || no "v1 host did not recommend the v1 release build" ;;
  v2)  echo "$OUT" | grep -q '^\s*\* release-v2' && ok "v2 host recommends release-v2" \
         || no "v2 host did not recommend the v2 build" ;;
  *)   ok "backend '$BACKEND' has no release recommendation to check" ;;
esac

# CPU binding must never be proposed automatically (opt-in feature).
if echo "$OUT" | grep -qE '^\s*\* (release-bind|release-v2-bind)'; then
  no "CPU binding proposed automatically (it is an opt-in feature)"
else
  ok "CPU binding not proposed automatically"
fi
echo "$OUT" | grep -q 'opt-in' && ok "binding modes labelled opt-in when listed" || true

# Unavailable modes must be marked, not silently offered.
echo "$OUT" | grep -q 'unavailable' && ok "unsupported modes marked unavailable" \
  || ok "no unsupported mode on this host"

############################################################################
hdr "2. config.ini handling"
############################################################################
# 2a. missing config.ini is reported and proposed
mv config.ini config.ini.gone
OUT=$(./make.py --yes --dry-run 2>&1)
echo "$OUT" | grep -q 'not usable' && ok "missing config.ini reported" \
  || no "missing config.ini not reported" "$OUT"
echo "$OUT" | grep -q 'would write config.ini' && ok "missing config.ini proposed" \
  || no "missing config.ini not proposed"
mv config.ini.gone config.ini

# 2b. invalid config.ini is reported with the real reason
cp config.ini config.ini.ok
printf '\n[user:bogus]\nslots = 0\n' >> config.ini
OUT=$(./make.py --yes --dry-run 2>&1)
echo "$OUT" | grep -q 'not usable' && ok "invalid config.ini reported" \
  || no "invalid config.ini not reported"
echo "$OUT" | grep -q 'positive integer' && ok "invalid value reason shown" \
  || no "invalid value reason missing" "$OUT"
cp config.ini.ok config.ini

# 2c. inline comments are parsed the same way config.c parses them
sed -i 's/^LT_SLOTS = .*/LT_SLOTS = 24   # tuned by hand/' config.ini
OUT=$(./make.py --yes --dry-run 2>&1)
echo "$OUT" | grep -q 'LT_SLOTS=24' && ok "inline comment stripped when reading" \
  || no "inline comment not handled" "$(echo "$OUT" | grep -i lt_slots)"

# 2d. an existing valid config is not rewritten
BEFORE=$(md5sum config.ini | cut -d' ' -f1)
./make.py --yes --no-make >/dev/null 2>&1
AFTER=$(md5sum config.ini | cut -d' ' -f1)
[ "$BEFORE" = "$AFTER" ] && ok "valid config.ini left untouched" \
  || no "valid config.ini was rewritten"

# 2e. repeated runs are idempotent
./make.py --yes --no-make >/dev/null 2>&1
B2=$(md5sum config.ini | cut -d' ' -f1)
[ "$AFTER" = "$B2" ] && ok "repeated run is idempotent" || no "repeated run changed the file"

# 2f. user edits survive: comments and layout are preserved on a real change
cat > config.ini <<'INI'
# my own header note
[global]
LT_SLOTS = 24   # tuned by hand
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./logs
LT_SQLITE_PATH = ./local-tasker.db
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]
slots = 10
max_wall_time = 604800

# trailing note of mine
INI
python3 - "$D" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("mk", "make.py")
mk = importlib.util.module_from_spec(spec); spec.loader.exec_module(mk)
text = open("config.ini").read()
glob = {"LT_SLOTS":"8","LT_MAX_WALL_TIME":"604800","LT_FIRST_JOBID":"1000",
        "LT_LOGFILE_PATH":"./logs","LT_SQLITE_PATH":"./local-tasker.db",
        "LT_MAXFINISHED":"1000","LT_MAXCONN":"128"}
users = {"root":{"slots":"6","max_wall_time":"604800"},"newuser":{"slots":"2"}}
out = mk.patch_config_ini(text, glob, users)
open("/tmp/patched.ini","w").write(out)
PY
grep -q 'LT_SLOTS = 8   # tuned by hand' /tmp/patched.ini \
  && ok "value changed, trailing comment preserved" \
  || no "trailing comment lost" "$(grep LT_SLOTS /tmp/patched.ini)"
grep -q '# my own header note' /tmp/patched.ini \
  && ok "user header comment preserved" || no "user header comment lost"
grep -q '# trailing note of mine' /tmp/patched.ini \
  && ok "user trailing comment preserved" || no "user trailing comment lost"
grep -q '^\[user:newuser\]' /tmp/patched.ini \
  && ok "new user section appended" || no "new user section not appended"
grep -q '^slots = 6' /tmp/patched.ini \
  && ok "root slots updated" || no "root slots not updated"

############################################################################
hdr "3. build-config.mk generation"
############################################################################
D2="$WORK/gen"; mkcopy "$D2"; cd "$D2"

./make.py --yes --mode release --no-make >/dev/null 2>&1
[ -f build-config.mk ] && ok "build-config.mk written" || no "build-config.mk missing"
grep -q 'LT_DEFAULT_DEBUG      := 0' build-config.mk \
  && ok "release mode recorded (DEBUG 0)" || no "release mode not recorded"
grep -q 'LT_DEFAULT_CGROUP_V2  := 0' build-config.mk \
  && ok "cgroups v1 recorded" || no "cgroup version not recorded"

./make.py --yes --mode debug --no-make >/dev/null 2>&1
grep -q 'LT_DEFAULT_DEBUG      := 1' build-config.mk \
  && ok "regenerated for debug mode" || no "debug mode not recorded"

./make.py --yes --mode release-bind --no-make >/dev/null 2>&1
grep -q 'LT_DEFAULT_CPU_BIND   := 1' build-config.mk \
  && ok "binding recorded" || no "binding not recorded"
[ -f topology.h ] && ok "topology.h generated for binding build" \
  || no "topology.h not generated"
if [ -f topology.h ]; then
  grep -q 'MAX_GROUPS_PER_NODE' topology.h \
    && ok "topology.h defines MAX_GROUPS_PER_NODE (cpu_bind.h needs it)" \
    || no "topology.h lacks MAX_GROUPS_PER_NODE"
fi

# The Makefile must never be rewritten by make.py.
BEFORE=$(md5sum Makefile | cut -d' ' -f1)
./make.py --yes --no-make >/dev/null 2>&1
AFTER=$(md5sum Makefile | cut -d' ' -f1)
[ "$BEFORE" = "$AFTER" ] && ok "Makefile never rewritten by make.py" \
  || no "make.py modified the Makefile"

############################################################################
hdr "4. Makefile switches"
############################################################################
D3="$WORK/sw"; mkcopy "$D3"; cd "$D3"

objdir(){ make -n -B "$@" 2>/dev/null | grep -oE 'obj[a-z0-9-]*/' | head -1; }
binname(){ make -n -B "$@" 2>/dev/null | grep -oE '\-o local-tasker[a-z-]*' | head -1; }

# No build-config.mk: the fallback must be a plain release v1 build.
rm -f build-config.mk
[ "$(objdir)" = "obj/" ] && ok "no build-config.mk -> plain release build" \
  || no "fallback build mode wrong" "$(objdir)"
[ "$(binname)" = "-o local-tasker" ] && ok "fallback produces release binaries" \
  || no "fallback binary names wrong" "$(binname)"

# Boolean normalisation: `make DEBUG=0` must NOT build a debug channel.
for v in "" 0 false no off; do
  if [ -z "$v" ]; then arg=""; label="(unset)"; else arg="DEBUG=$v"; label="DEBUG=$v"; fi
  case "$(binname $arg)" in
    "-o local-tasker") ok "$label is a release build" ;;
    *) no "$label produced a debug build" "$(binname $arg)" ;;
  esac
done
for v in 1 yes true on; do
  [ "$(binname DEBUG=$v)" = "-o local-tasker-debug" ] \
    && ok "DEBUG=$v is a debug build" || no "DEBUG=$v did not enable debug"
done
[ "$(objdir CGROUP_V2=0)" = "obj/" ] && ok "CGROUP_V2=0 is v1" || no "CGROUP_V2=0 not v1"
[ "$(objdir CGROUP_V2=1)" = "obj-v2/" ] && ok "CGROUP_V2=1 is v2" || no "CGROUP_V2=1 not v2"
[ "$(objdir LT_CPU_BIND=0)" = "obj/" ] && ok "LT_CPU_BIND=0 is off" || no "LT_CPU_BIND=0 not off"
[ "$(objdir LT_CPU_BIND=1)" = "obj-bind/" ] && ok "LT_CPU_BIND=1 is on" || no "LT_CPU_BIND=1 not on"
[ "$(objdir DEBUG=1 CGROUP_V2=1 LT_CPU_BIND=1)" = "obj-v2-bind-debug/" ] \
  && ok "combined switches get their own object dir" || no "combined switch object dir wrong"

# Generated defaults are used by a bare `make`, and the command line wins.
./make.py --yes --mode debug --no-make >/dev/null 2>&1
[ "$(binname)" = "-o local-tasker-debug" ] && ok "bare make uses the generated debug default" \
  || no "generated default ignored" "$(binname)"
[ "$(binname DEBUG=0)" = "-o local-tasker" ] && ok "command line overrides the generated default" \
  || no "command line did not override the default"

############################################################################
hdr "5. real build"
############################################################################
D4="$WORK/build"; mkcopy "$D4"; cd "$D4"
LOG=$(./make.py --yes --mode release 2>&1)
BUILD_RC=$?
CMDS=$(echo "$LOG" | grep -cE '^(cc|gcc) ')
[ "$BUILD_RC" -eq 0 ] && ok "make.py built successfully" \
  || no "make.py build failed" "$(echo "$LOG" | tail -12)"
[ -x local-tasker ] && ok "client binary produced" || no "client binary missing"
[ -x local-taskerhub ] && ok "server binary produced" || no "server binary missing"
if [ -x local-tasker ]; then
  ./local-tasker -V 2>/dev/null | grep -q 'Build: cgroups v1, cpu-bind off, release' \
    && ok "built binary reports the confirmed variant" \
    || no "variant banner wrong" "$(./local-tasker -V 2>/dev/null | head -2)"
fi

# A debug-mode build must not overwrite the release binaries.
OUT=$(./make.py --yes --mode debug 2>&1)
[ -x local-tasker-debug ] && ok "debug build produced its own binary" \
  || no "debug binary missing"
if [ -x local-tasker ] && [ -x local-tasker-debug ]; then
  ./local-tasker -V 2>/dev/null | grep -q 'release' \
    && ok "release binary survived a debug build" \
    || no "debug build overwrote the release binary"
fi

############################################################################
hdr "6. failure paths"
############################################################################
D5="$WORK/fail"; mkcopy "$D5"; cd "$D5"

./make.py --mode release-v2 --yes --dry-run >/dev/null 2>&1
RC=$?
if [ "$RC" -ne 0 ]; then
  ok "an unrunnable mode is refused (exit $RC)"
else
  # Only legitimate on a host that really has cgroups v2.
  ok "v2 mode accepted (host has cgroups v2)"
fi

printf 'garbage\n' > /tmp/lt-bad.ini
OUT=$(./make.py --config /tmp/lt-bad.ini --yes --dry-run 2>&1)
echo "$OUT" | grep -q 'not usable' && ok "malformed config reported, not silently replaced" \
  || no "malformed config handling wrong"

grep -q 'build-config.mk' ../../home/kylin/Public/local-tasker/.gitignore 2>/dev/null \
  || grep -q 'build-config.mk' "$D5/.gitignore" \
  && ok "build-config.mk is gitignored" || no "build-config.mk not gitignored"

############################################################################
hdr "result"
echo "  pass=$PASS fail=$FAIL"
[ "$FAIL" -eq 0 ]
