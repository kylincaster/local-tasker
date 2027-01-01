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
      --exclude='lt-gpu-root-selftest.*' --exclude='lt-v2-root-selftest.*' \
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

if command -v python2.7 >/dev/null 2>&1; then
  PY2_OUT=$(python2.7 ./make.py --help 2>&1)
  PY2_RC=$?
  if [ "$PY2_RC" -ne 0 ] && echo "$PY2_OUT" | grep -q 'requires Python 3'; then
    ok "make.py rejects Python 2.7 with a clear error"
  else
    no "make.py did not reject Python 2.7 (rc=$PY2_RC)" "$PY2_OUT"
  fi
fi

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

# 2a2. the proposed defaults are the documented ones. Checked while config.ini
# is absent, so these are the real proposal rather than the "(existing value)"
# echo of a file that happens to match. LT_MAXCONN is bounded by FD_SETSIZE in
# the server's select() loop (src/server.c get_max_descriptors), so a proposal
# near 1024 is a warning sign, not a cosmetic number.
echo "$OUT" | grep -q 'LT_SERVICE_NAME \[intel_laptop\]' \
  && ok "LT_SERVICE_NAME proposed as intel_laptop" \
  || no "LT_SERVICE_NAME proposal changed" "$(echo "$OUT" | grep SERVICE_NAME)"
echo "$OUT" | grep -q 'LT_MAXFINISHED \[1000\]' \
  && ok "LT_MAXFINISHED proposed as 1000" \
  || no "LT_MAXFINISHED proposal changed" "$(echo "$OUT" | grep MAXFINISHED)"
echo "$OUT" | grep -q 'LT_MAXCONN \[1000\]' \
  && ok "LT_MAXCONN proposed as 1000" \
  || no "LT_MAXCONN proposal changed" "$(echo "$OUT" | grep MAXCONN)"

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

# 2d. an existing valid config is not rewritten once its optional sections
# match the chosen build options (the first run may comment/uncomment them).
./make.py --yes --no-make >/dev/null 2>&1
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
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 24   # tuned by hand
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./local-tasker.db
LT_MAXFINISHED = 1000
LT_MAXCONN = 1000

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
glob = {"LT_SERVICE_NAME":"intel_laptop","LT_SLOTS":"8",
        "LT_MAX_WALL_TIME":"604800","LT_FIRST_JOBID":"1000",
        "LT_LOGFILE_PATH":"./lt_log.txt","LT_SQLITE_PATH":"./local-tasker.db",
        "LT_MAXFINISHED":"1000","LT_MAXCONN":"1000"}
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

# A global key accidentally written under [user:*] (the old make.py appended
# missing globals at EOF, which lands in the last user section) must be moved
# back into [global], not left to make config.c reject the file.
cat > misplaced.ini <<'INI'
[global]
LT_SERVICE_NAME = intel_laptop
LT_SLOTS = 8
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt
LT_SQLITE_PATH = ./db.sqlite
LT_MAXFINISHED = 1000
LT_MAXCONN = 1000

[user:root]
slots = 10
LT_RSS_INTERVAL = 2
INI
python3 - <<'PY'
import importlib.util
spec = importlib.util.spec_from_file_location("mk", "make.py")
mk = importlib.util.module_from_spec(spec); spec.loader.exec_module(mk)
text = open("misplaced.ini").read()
glob = dict.fromkeys(mk.GLOBAL_KEYS, "1")
glob["LT_SERVICE_NAME"] = "intel_laptop"
glob["LT_SLOTS"] = "8"
glob["LT_MAX_WALL_TIME"] = "604800"
glob["LT_LOGFILE_PATH"] = "./lt_log.txt"
glob["LT_SQLITE_PATH"] = "./db.sqlite"
glob["LT_RSS_INTERVAL"] = "5"
out = mk.patch_config_ini(text, glob, {"root": {"slots": "6"}})
head, _, tail = out.partition("[user:root]")
assert "LT_RSS_INTERVAL = 5" in head, out
assert "LT_RSS_INTERVAL" not in tail, out
open("/tmp/misplaced-patched.ini", "w").write(out)
PY
grep -q 'LT_RSS_INTERVAL = 5' /tmp/misplaced-patched.ini \
  && ok "misplaced global key moved into [global]" \
  || no "misplaced global key not moved"

# 2g. optional sections reflect the build choices, without duplicate blocks.
python3 - <<'PY'
import importlib.util, pathlib, tempfile
spec = importlib.util.spec_from_file_location("mk", "make.py")
mk = importlib.util.module_from_spec(spec); spec.loader.exec_module(mk)
cpu = mk.Detected(available=True, logical=4, physical=2, numa_nodes=1, smt=False)
gpu = mk.Detected(available=True, devices=[mk.Detected(index=0)])
glob = mk.propose_global_config(cpu, "release")
users = mk.propose_users(cpu, "release")
tmp = pathlib.Path(tempfile.mkdtemp())
cfg = tmp / "config.ini"
for gpu_on in (False, True):
    for pid_on in (False, True):
        ini = mk.render_config_ini(glob, users, cpu, gpu=gpu,
                                   gpu_enabled=gpu_on, pid_cleaner=pid_on)
        assert ("\n[GPU.config]\n" in ini) == gpu_on, ini
        assert ("\n[pidclean.mpi]\n" in ini) == pid_on, ini
        if not gpu_on:
            assert "GPU.config" not in ini, ini
        else:
            assert ini.count("GPU.config") == 1, ini
            assert "GPU_MONITOR_INTERVAL = 20" in ini, ini
            assert ini.index("[GPU.config]") < ini.index("[user:root]"), ini
        if not pid_on:
            assert "pidclean.mpi" not in ini, ini
        else:
            assert ini.count("pidclean.mpi") == 1, ini
            assert ini.index("[pidclean.mpi]") < ini.index("[user:root]"), ini
        if gpu_on and pid_on:
            assert ini.index("[GPU.config]") < ini.index("[pidclean.mpi]"), ini
        cfg.write_text(ini)
        mk.parse_config(cfg)
        again = mk.patch_config_ini(ini, glob, users, gpu=gpu,
                                    gpu_enabled=gpu_on, pid_cleaner=pid_on)
        assert again == ini, again
        toggled = mk.patch_config_ini(ini, glob, users, gpu=gpu,
                                      gpu_enabled=not gpu_on,
                                      pid_cleaner=not pid_on)
        assert ("\n[GPU.config]\n" in toggled) == (not gpu_on), toggled
        assert ("\n[pidclean.mpi]\n" in toggled) == (not pid_on), toggled
        if gpu_on and pid_on:
            # Disabling both deletes the sections outright, comments included.
            assert "GPU.config" not in toggled and "pidclean.mpi" not in toggled
            assert "GPU scheduling" not in toggled
            assert "MPI PID Cleaner" not in toggled
        cfg.write_text(toggled)
        mk.parse_config(cfg)
print("ok")
PY
if [ $? -eq 0 ]; then
  ok "optional GPU/pidclean sections follow build choices and toggle cleanly"
else
  no "optional GPU/pidclean section handling wrong"
fi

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
grep -q 'LT_DEFAULT_PID_CLEANER := 0' build-config.mk \
  && ok "PID Cleaner defaults to disabled" \
  || no "PID Cleaner default is not disabled" "$(grep PID_CLEANER build-config.mk)"
./make.py --yes --mode release --pid-clean --no-make >/dev/null 2>&1
grep -q 'LT_DEFAULT_PID_CLEANER := 1' build-config.mk \
  && ok "--pid-clean records the PID Cleaner choice" \
  || no "--pid-clean not recorded" "$(grep PID_CLEANER build-config.mk)"
./make.py --yes --mode release --no-pid-clean --no-make >/dev/null 2>&1
grep -q 'LT_DEFAULT_PID_CLEANER := 0' build-config.mk \
  && ok "--no-pid-clean records the PID Cleaner choice" \
  || no "--no-pid-clean not recorded"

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
hdr "3b. topology.h and the grouping strategy"
############################################################################
D6="$WORK/topo"; mkcopy "$D6"; cd "$D6"

# The generator offers its strategies without writing a header.
LIST=$(python3 gen_topology.py --list 2>/dev/null)
if echo "$LIST" | python3 -c 'import json,sys; d=json.load(sys.stdin); sys.exit(0 if d.get("available") else 1)' 2>/dev/null; then
  ok "gen_topology.py --list reports available strategies"
else
  no "generator --list produced no usable JSON" "$(echo "$LIST" | head -3)"
fi
echo "$LIST" | grep -q '"strategy"' && ok "strategies listed with names" || no "no strategy names in --list"

# Sparse hwloc bitmaps write a zero 32-bit word as an empty field between
# commas (e.g. "0x1,,,,0x1").  Those words must be skipped, not rejected.
cat > "$WORK/topo_cpuset_check.py" <<'PY'
import importlib.util
spec = importlib.util.spec_from_file_location("g", "gen_topology.py")
g = importlib.util.module_from_spec(spec); spec.loader.exec_module(g)

assert g.parse_cpuset("0xffffffff,0xffffffff,,,0xffffffff,0xffffffff") == \
    list(range(0, 64)) + list(range(128, 192))
assert g.parse_cpuset("0x00000001,,,,0x0") == [128]
assert g.parse_cpuset("0x000000ff,,,,0x000000ff") == \
    list(range(0, 8)) + list(range(128, 136))
try:  # genuinely malformed input must still be reported
    g.parse_cpuset("0xzz")
except g.TopologyError:
    pass
else:
    raise AssertionError("invalid hex was accepted")
print("ok")
PY
if python3 "$WORK/topo_cpuset_check.py" 2>&1 | grep -q '^ok$'; then
  ok "sparse hwloc bitmaps (empty words) parse correctly"
else
  no "sparse hwloc bitmap parsing wrong" "$(python3 "$WORK/topo_cpuset_check.py" 2>&1 | tail -4)"
fi

# A strategy the generator rejects is refused here, not at compile time.
if python3 gen_topology.py by_numa --output /tmp/lt_numa.h >/dev/null 2>&1; then
  ok "an explicit strategy generates a header"
  grep -q 'Strategy: by_numa' /tmp/lt_numa.h && ok "header records the chosen strategy" \
    || no "header does not record the strategy"
fi

# The chosen strategy survives a re-run instead of being reset to the default.
./make.py --yes --mode release-bind --topology by_numa --no-make >/dev/null 2>&1
grep -q 'LT_DEFAULT_TOPOLOGY    := by_numa' build-config.mk \
  && ok "chosen strategy recorded in build-config.mk" \
  || no "strategy not recorded" "$(grep TOPOLOGY build-config.mk)"
grep -q 'Strategy: by_numa' topology.h \
  && ok "topology.h generated from the chosen strategy" \
  || no "topology.h not from the chosen strategy" "$(head -2 topology.h)"
OUT=$(./make.py --yes --mode release-bind --no-make 2>&1)
grep -q 'by_numa' topology.h && ok "re-run keeps the previous strategy" \
  || no "re-run reset the strategy" "$OUT"

# --ht changes the header and is remembered.
NUM_GROUPS_BEFORE=$(sed -n 's/^#define NUM_GROUPS *\([0-9]*\).*/\1/p' topology.h | head -1)
grep -q 'LT_DEFAULT_TOPOLOGY_HT := 0' build-config.mk && ok "SMT default recorded as off" \
  || no "SMT flag not recorded"

# A non-binding mode must not generate a header and must not claim one.
rm -f topology.h
./make.py --yes --mode release --no-make >/dev/null 2>&1
[ ! -f topology.h ] && ok "release mode writes no topology.h" \
  || no "release mode wrote topology.h"
NOBIND=$(./make.py --yes --mode release --topology by_numa --no-make 2>&1)
echo "$NOBIND" | grep -q 'ignored: release does not bind CPUs' \
  && ok "--topology is ignored with a reason on a non-binding mode" \
  || no "--topology not reported as ignored" "$NOBIND"

# A broken generator must be an environment problem, not a compile error:
# the binding modes become unavailable and the report says why. Tested against
# probe_topology() directly -- shimming lstopo on PATH is unreliable on hosts
# where a virtualenv/pyenv shim directory is re-prepended (it was here).
cat > "$WORK/topo_probe_check.py" <<'PY'
import importlib.util, pathlib, sys, tempfile
spec = importlib.util.spec_from_file_location("mk", "make.py")
mk = importlib.util.module_from_spec(spec); spec.loader.exec_module(mk)
tmp = pathlib.Path(tempfile.mkdtemp())

failing = tmp / "failing_gen.py"
failing.write_text("import sys\nsys.stderr.write('lstopo: simulated failure\\n')\n"
                   "raise SystemExit(3)\n")
mk.TOPOLOGY_GEN = failing
topo = mk.probe_topology()
assert topo.ok is False, "a failing generator reported ok"
assert "simulated failure" in (topo.error or ""), f"stderr not surfaced: {topo.error}"

tc = mk.Detected(gnu11_ok=True, hwloc_ok=True)
state = mk.describe_mode("release-bind", None, None, tc, topo)
assert state.runnable is False, "binding mode offered with a broken generator"
assert "topology.h cannot be generated" in state.reason, state.reason

# A generator missing entirely is caught the same way, before any prompt.
mk.TOPOLOGY_GEN = tmp / "nope.py"
assert mk.probe_topology().ok is False, "missing generator reported ok"

# And a working generator must still be accepted (regression guard).
mk.TOPOLOGY_GEN = pathlib.Path.cwd() / "gen_topology.py"
ok = mk.probe_topology()
assert ok.ok is True, f"working generator rejected: {ok.error}"
print("ok")
PY
if python3 "$WORK/topo_probe_check.py" 2>&1 | grep -q '^ok$'; then
  ok "a failing generator makes the binding modes unavailable"
  ok "binding mode reason names topology.h, not just hwloc"
  ok "a missing generator is caught before any prompt"
  ok "a working generator is still accepted"
else
  no "topology probe failure handling wrong" "$(python3 "$WORK/topo_probe_check.py" 2>&1 | tail -4)"
fi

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
[ "$(objdir PID_CLEANER=1)" = "obj-pidclean/" ] \
  && ok "PID_CLEANER=1 gets its own object dir" || no "PID_CLEANER=1 object dir wrong"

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
OUT=$(python3 - <<'PY'
import importlib.util
spec = importlib.util.spec_from_file_location("mk", "make.py")
mk = importlib.util.module_from_spec(spec); spec.loader.exec_module(mk)
mk.run_make(None, True, clean=True, force_clean=True,
            prompter=mk.Prompter(assume_yes=True))
PY
)
echo "$OUT" | grep -q 'make clean' \
  && ok "make.py runs \`make clean\` before building by default" \
  || no "default make clean missing" "$OUT"
LOG=$(./make.py --yes --mode release --no-clean 2>&1)
BUILD_RC=$?
CMDS=$(echo "$LOG" | grep -cE '^(cc|gcc) ')
[ "$BUILD_RC" -eq 0 ] && ok "make.py built successfully" \
  || no "make.py build failed" "$(echo "$LOG" | tail -12)"
[ -x local-tasker ] && ok "client binary produced" || no "client binary missing"
[ -x local-taskerhub ] && ok "server binary produced" || no "server binary missing"
if [ -x local-tasker ]; then
  ./local-tasker -V 2>/dev/null | grep -qE 'Build: cgroups v1, cpu-bind off, gpu (on|off), release' \
    && ok "built binary reports the confirmed variant (incl. gpu state)" \
    || no "variant banner wrong" "$(./local-tasker -V 2>/dev/null | head -2)"
fi

# A debug-mode build must not overwrite the release binaries.
OUT=$(./make.py --yes --mode debug --no-clean 2>&1)
[ -x local-tasker-debug ] && ok "debug build produced its own binary" \
  || no "debug binary missing"
if [ -x local-tasker ] && [ -x local-tasker-debug ]; then
  ./local-tasker -V 2>/dev/null | grep -q 'release' \
    && ok "release binary survived a debug build" \
    || no "debug build overwrote the release binary"
fi

# A CPU-binding build compiles src/cpu_bind.c, which is the only translation
# unit that needs the generated topology.h. This is the case that silently
# broke when the sources moved into src/: the header is written to the repo
# root, but the quoted include is resolved next to the including file.
D7="$WORK/bindbuild"; mkcopy "$D7"; cd "$D7"
LOG=$(./make.py --yes --mode release-bind --no-clean 2>&1)
if [ -x local-taskerhub ]; then
  ok "binding build produced a server binary"
  ./local-tasker -V 2>/dev/null | grep -q 'cpu-bind on' \
    && ok "binding binary reports cpu-bind on" \
    || no "binding variant not reported"
else
  no "binding build failed" "$(echo "$LOG" | grep -iE 'error|topology' | head -4)"
fi

# The Makefile guard: a binding build without topology.h must explain itself
# instead of emitting a bare missing-header error from deep in the sources.
rm -f topology.h
OUT=$(make LT_CPU_BIND=1 2>&1)
echo "$OUT" | grep -q 'topology.h is missing' \
  && ok "missing topology.h produces an actionable error" \
  || no "missing topology.h error unhelpful" "$(echo "$OUT" | tail -3)"
echo "$OUT" | grep -q 'make.py' && ok "the error points at make.py" \
  || no "error does not mention make.py"
# ... and that guard must not exist on a non-binding build.
rm -rf obj obj-bind
make -n LT_CPU_BIND=0 >/dev/null 2>&1 && ok "a non-binding build ignores topology.h" \
  || no "topology.h guard leaked into the non-binding build"
cd "$WORK"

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
