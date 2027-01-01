#!/usr/bin/env python3
"""
make.py — one-time environment setup and build configuration for LocalTasker.


What it does
------------
1. Scans the machine: CPU/NUMA topology, cgroups v1/v2, toolchain, headers.
2. Reads (or proposes) config.ini — the server's runtime configuration.
3. Proposes a build mode that the detected environment can actually run.
4. Lets you confirm or adjust every choice (Enter accepts the proposal).
5. Writes build-config.mk (consumed by the Makefile) and, if you confirm,
   config.ini; then runs `make` unless told not to.

What it does NOT do
-------------------
It never rewrites the Makefile. The Makefile keeps the compilation rules and
switch semantics; build-config.mk only supplies defaults. `-include
build-config.mk` means a plain `make` still works when the file is absent, and
command-line arguments (`make DEBUG=1`, `make CGROUP_V2=0`) always override
whatever was confirmed here. Nothing re-runs detection during a build.

Usage
-----
    ./make.py                     # interactive: detect, propose, confirm, build
    ./make.py --yes               # accept every proposal and build
    ./make.py --yes --mode debug  # non-interactive, explicit build mode
    ./make.py --dry-run           # show what would change, write nothing
    ./make.py --no-make           # configure only, do not build
    ./make.py --no-clean          # build without `make clean` first
    ./make.py --force-clean       # clean even if a hub is running (kills it)

    # CPU-binding builds also choose how topology.h groups cores:
    ./make.py --mode release-bind --topology by_numa --ht

    # MPI PID Cleaner is off by default; opt in interactively or explicitly:
    ./make.py --pid-clean
    ./make.py --no-pid-clean

    # GPU support is detected when an NVIDIA GPU is present and proposed
    # (default: yes); the user still confirms it unless --gpu/--no-gpu was given:
    ./make.py --gpu         # force GPU support on (skip the question)
    ./make.py --no-gpu      # build the CPU-only variant (skip the question)

Exit status: 0 on success, 1 on an environment/config problem, 2 on bad usage.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import xml.etree.ElementTree as ET
from pathlib import Path

REPO = Path(__file__).resolve().parent
BUILD_CONFIG = REPO / "build-config.mk"
CONFIG_INI = REPO / "config.ini"
TOPOLOGY_H = REPO / "topology.h"
TOPOLOGY_GEN = REPO / "gen_topology.py"

# Grouping strategies understood by gen_topology.py, in its own
# preference order, with the trade-off each one makes. `by_numa` is the
# coarsest (one group per NUMA node, memory locality preserved) and `by_core`
# the finest.
TOPOLOGY_STRATEGIES = {
    "by_l2": "one group per L2 cache — the usual per-core split",
    "by_core": "one group per physical core — finest granularity",
    "by_l1": "one group per L1 cache — same as by_core on most x86",
    "by_l3": "one group per L3 cache — wide groups, one per CCX/LLC",
    "by_numa": "one group per NUMA node — widest, best memory locality",
}
TOPOLOGY_ORDER = tuple(TOPOLOGY_STRATEGIES)

# Build modes. `needs` lists the capabilities the mode cannot work without.
MODES = {
    "release": {
        "debug": 0,
        "cgroup_v2": 0,
        "cpu_bind": 0,
        "label": "release, cgroups v1, no CPU binding",
        "desc": "the deployed configuration; needs root at runtime",
    },
    "release-bind": {
        "debug": 0,
        "cgroup_v2": 0,
        "cpu_bind": 1,
        "label": "release, cgroups v1, CPU binding",
        "desc": "pins jobs to CPU groups; needs hwloc and root",
    },
    "release-v2": {
        "debug": 0,
        "cgroup_v2": 1,
        "cpu_bind": 0,
        "label": "release, cgroups v2, no CPU binding",
        "desc": "unified cgroup hierarchy host",
    },
    "release-v2-bind": {
        "debug": 0,
        "cgroup_v2": 1,
        "cpu_bind": 1,
        "label": "release, cgroups v2, CPU binding",
        "desc": "unified hierarchy plus CPU pinning",
    },
    "debug": {
        "debug": 1,
        "cgroup_v2": 0,
        "cpu_bind": 0,
        "label": "debug, non-root test channel",
        "desc": "no cgroups, no root, own socket/DB; never deploy",
    },
}

MODE_ORDER = ["release", "release-bind", "release-v2", "release-v2-bind", "debug"]

# config.ini global keys, in the order config.c expects them.
# Required keys must be present; optional ones may be omitted (config.c falls
# back to the documented default). Both are accepted while parsing.
REQUIRED_GLOBAL_KEYS = [
    "LT_SERVICE_NAME",
    "LT_SLOTS",
    "LT_MAX_WALL_TIME",
    "LT_FIRST_JOBID",
    "LT_LOGFILE_PATH",
    "LT_SQLITE_PATH",
    "LT_MAXFINISHED",
    "LT_MAXCONN",
]
OPTIONAL_GLOBAL_KEYS = [
    "LT_RSS_INTERVAL",
]
GLOBAL_KEYS = REQUIRED_GLOBAL_KEYS + OPTIONAL_GLOBAL_KEYS

BOLD = "\033[1m"
DIM = "\033[2m"
RED = "\033[31m"
GREEN = "\033[32m"
YELLOW = "\033[33m"
OFF = "\033[0m"


def colour_enabled() -> bool:
    return sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


def style(text: str, code: str) -> str:
    return f"{code}{text}{OFF}" if colour_enabled() else text


def heading(text: str) -> None:
    print()
    print(style(text, BOLD))


def ok(text: str) -> None:
    print(f"  {style('ok', GREEN)}    {text}")


def warn(text: str) -> None:
    print(f"  {style('warn', YELLOW)}  {text}")


def bad(text: str) -> None:
    print(f"  {style('FAIL', RED)}  {text}")


def info(text: str) -> None:
    print(f"        {text}")


# ---------------------------------------------------------------------------
# Environment detection
# ---------------------------------------------------------------------------


class Detected(dict):
    """Detection result container with attribute access for readability."""

    def __getattr__(self, item):  # pragma: no cover - trivial
        try:
            return self[item]
        except KeyError as exc:
            raise AttributeError(item) from exc


def _read(path: str, default: str | None = None) -> str | None:
    try:
        return Path(path).read_text().strip()
    except OSError:
        return default


def _cpu_ids() -> list[int]:
    """/sys/devices/system/cpu/cpuN -> [0, 1, ...] (no /proc or hwloc needed)."""
    base = Path("/sys/devices/system/cpu")
    ids = []
    if not base.is_dir():
        return ids
    for entry in base.iterdir():
        m = re.fullmatch(r"cpu(\d+)", entry.name)
        if m:
            ids.append(int(m.group(1)))
    return sorted(ids)


def detect_cpu_sysfs() -> Detected:
    """Topology straight from sysfs: works without hwloc installed."""
    cpus = _cpu_ids()
    cores: set[tuple[int, int]] = set()
    packages: set[int] = set()
    nodes: dict[int, list[int]] = {}

    for cpu in cpus:
        base = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
        pkg = _read(str(base / "physical_package_id"))
        core = _read(str(base / "core_id"))
        if pkg is not None and core is not None:
            cores.add((int(pkg), int(core)))
            packages.add(int(pkg))

    node_base = Path("/sys/devices/system/node")
    if node_base.is_dir():
        for entry in node_base.iterdir():
            m = re.fullmatch(r"node(\d+)", entry.name)
            if not m:
                continue
            node_id = int(m.group(1))
            members = []
            for cpu_dir in entry.glob("cpu*"):
                m2 = re.fullmatch(r"cpu(\d+)", cpu_dir.name)
                if m2:
                    members.append(int(m2.group(1)))
            nodes[node_id] = sorted(members)

    logical = len(cpus)
    physical = len(cores) or logical
    return Detected(
        source="sysfs",
        logical=logical,
        physical=physical,
        packages=len(packages) or 1,
        numa_nodes=len(nodes) or 1,
        numa=nodes,
        smt=logical > physical,
    )


def detect_cpu_hwloc() -> Detected | None:
    """Topology from `lstopo --of xml`, the same source gen_topology uses.

    Returns None when lstopo is missing or the XML cannot be understood; the
    caller then falls back to sysfs.
    """
    lstopo = shutil.which("lstopo")
    if lstopo is None:
        return None
    try:
        proc = subprocess.run(
            [lstopo, "--of", "xml"],
            capture_output=True,
            text=True,
            timeout=20,
            check=True,
        )
    except (subprocess.SubprocessError, OSError):
        return None
    try:
        root = ET.fromstring(proc.stdout)
    except ET.ParseError:
        return None

    counts: dict[str, int] = {}
    nodes: dict[int, int] = {}
    for el in root.iter("object"):
        kind = el.get("type", "")
        counts[kind] = counts.get(kind, 0) + 1
        if kind == "NUMANode":
            idx = el.get("os_index")
            try:
                node_id = int(idx) if idx is not None else 0
            except ValueError:
                node_id = 0
            nodes[node_id] = counts["NUMANode"]

    logical = counts.get("PU", 0)
    physical = counts.get("Core", 0) or logical
    if not logical:
        return None
    return Detected(
        source="hwloc/lstopo",
        logical=logical,
        physical=physical,
        packages=counts.get("Package", 1) or 1,
        numa_nodes=len(nodes) or 1,
        numa=nodes,
        smt=logical > physical,
        cache_counts={
            "L1": counts.get("L1Cache", 0),
            "L2": counts.get("L2Cache", 0),
            "L3": counts.get("L3Cache", 0),
        },
    )


def detect_cgroups() -> Detected:
    """Decide which cgroup backend this host really provides.

    The v2 test is the cgroup.controllers *file*, not a directory: hybrid hosts
    (systemd on cgroups v1) also have /sys/fs/cgroup/unified, and mistaking that
    for a working v2 hierarchy is exactly how a server ends up built for a
    backend it cannot use.
    """
    v2_file = Path("/sys/fs/cgroup/cgroup.controllers")
    v2_available = False
    v2_controllers: list[str] = []
    if v2_file.is_file():
        text = _read(str(v2_file), "") or ""
        v2_controllers = text.split()
        v2_available = True

    def controller(rel: str, probe: str) -> Detected:
        path = Path(rel)
        exists = path.is_dir()
        return Detected(
            path=rel,
            exists=exists,
            writable=exists and os.access(rel, os.W_OK),
            probe_present=exists and (path / probe).exists(),
        )

    cpu = controller("/sys/fs/cgroup/cpu", "cpu.cfs_quota_us")
    freezer = controller("/sys/fs/cgroup/freezer", "freezer.state")
    cpuset = controller("/sys/fs/cgroup/cpuset", "cpuset.cpus")

    v1_usable = cpu.exists and freezer.exists
    v2_usable = v2_available and "cpu" in v2_controllers

    return Detected(
        v2_available=v2_available,
        v2_usable=v2_usable,
        v2_controllers=v2_controllers,
        cpu=cpu,
        freezer=freezer,
        cpuset=cpuset,
        v1_available=cpu.exists or freezer.exists,
        v1_usable=v1_usable,
        is_root=os.geteuid() == 0,
        effective="v1" if v1_usable and not v2_usable else
                  "v2" if v2_usable and not v1_usable else
                  "both" if v1_usable and v2_usable else "none",
    )


GPU_SMI_FALLBACKS = ("/usr/lib/wsl/lib/nvidia-smi", "/usr/bin/nvidia-smi")


def detect_gpu() -> Detected:
    """Detect NVIDIA GPUs through the nvidia-smi CLI.

    The GPU implementation shells out to nvidia-smi, so no NVML/CUDA headers
    are needed for the build. Detection succeeds when nvidia-smi exits 0 and
    prints at least one parseable device line.
    """
    tool = shutil.which("nvidia-smi")
    if not tool:
        for candidate in GPU_SMI_FALLBACKS:
            if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
                tool = candidate
                break
    if not tool:
        return Detected(
            available=False,
            count=0,
            tool=None,
            devices=[],
            reason="nvidia-smi not found (checked PATH, "
                   "/usr/lib/wsl/lib/nvidia-smi, /usr/bin/nvidia-smi)",
            note="GPU support unavailable; building the CPU-only variant",
        )

    cmd = [tool, "--query-gpu=index,name,memory.total,uuid,pci.bus_id",
           "--format=csv,noheader,nounits"]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
    except subprocess.TimeoutExpired:
        return Detected(
            available=False, count=0, tool=tool, devices=[],
            reason="nvidia-smi timed out after 10s",
            note="GPU support unavailable; building the CPU-only variant",
        )
    except (subprocess.SubprocessError, OSError) as exc:
        return Detected(
            available=False, count=0, tool=tool, devices=[],
            reason=f"cannot run nvidia-smi: {exc}",
            note="GPU support unavailable; building the CPU-only variant",
        )
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip().splitlines()
        reason = f"nvidia-smi exited with status {proc.returncode}"
        if detail:
            reason += f": {detail[0]}"
        return Detected(
            available=False, count=0, tool=tool, devices=[],
            reason=reason,
            note="GPU support unavailable; building the CPU-only variant",
        )

    devices: list[Detected] = []
    for line in (proc.stdout or "").splitlines():
        line = line.strip()
        if not line:
            continue
        parts = [part.strip() for part in line.split(",")]
        if len(parts) < 5:
            continue
        try:
            index = int(parts[0])
            memory = int(float(parts[-3])) if parts[-3] else 0
        except (ValueError, TypeError):
            continue
        name = ",".join(parts[1:-3]).strip()
        uuid = parts[-2]
        bus_id = parts[-1]
        devices.append(Detected(
            index=index,
            name=name,
            memory=memory,
            memory_total=memory,
            memory_mb=memory,
            uuid=uuid,
            bus_id=bus_id,
            pci_bus_id=bus_id,
        ))

    if not devices:
        return Detected(
            available=False, count=0, tool=tool, devices=[],
            reason="nvidia-smi reported no NVIDIA GPUs",
            note="GPU support unavailable; building the CPU-only variant",
        )

    names = ", ".join(dev.name for dev in devices)
    return Detected(
        available=True,
        count=len(devices),
        tool=tool,
        devices=devices,
        reason=None,
        note=f"{len(devices)} NVIDIA GPU(s) detected: {names}",
    )


def compile_probe(source: str, extra: list[str] | None = None) -> tuple[bool, str]:
    """Compile+link a tiny program. Returns (success, diagnostic)."""
    cc = os.environ.get("CC", "cc")
    if shutil.which(cc) is None:
        return False, f"{cc} not found"
    with tempfile.TemporaryDirectory(prefix="lt-probe-") as tmp:
        src = Path(tmp) / "probe.c"
        out = Path(tmp) / "probe"
        src.write_text(source)
        cmd = [cc, str(src), "-o", str(out), *(extra or [])]
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        except (subprocess.SubprocessError, OSError) as exc:
            return False, str(exc)
        if proc.returncode != 0:
            first = (proc.stderr or "").strip().splitlines()
            return False, first[0] if first else f"exit {proc.returncode}"
    return True, ""


def detect_toolchain() -> Detected:
    cc = os.environ.get("CC", "cc")
    cc_path = shutil.which(cc)

    gnu11_ok, gnu11_msg = compile_probe("int main(void){return 0;}\n",
                                        ["-std=gnu11"])
    # The header may live outside /usr/include on multiarch/multi-lib systems,
    # so the compile+link probe is what actually decides; the file check is only
    # a hint for the report.
    sqlite_h = any(
        Path(p).exists()
        for p in ("/usr/include/sqlite3.h",
                  "/usr/local/include/sqlite3.h",
                  "/usr/include/x86_64-linux-gnu/sqlite3.h")
    )
    sqlite_ok, sqlite_msg = compile_probe(
        '#include <sqlite3.h>\nint main(void){sqlite3_open(":memory:",0);return 0;}\n',
        ["-lsqlite3"],
    )
    sqlite_cli = shutil.which("sqlite3")
    pthread_ok, pthread_msg = compile_probe(
        '#include <pthread.h>\nstatic void *f(void *a){(void)a;return 0;}\n'
        'int main(void){pthread_t t;(void)f;return pthread_create(&t,0,f,0);}\n',
        ["-lpthread"],
    )

    site = shutil.which("python3") or sys.executable
    lstopo = shutil.which("lstopo")
    hwloc_calc = shutil.which("hwloc-calc")
    make = shutil.which("make")

    return Detected(
        cc=cc,
        cc_path=cc_path,
        cc_version=(_read_version([cc, "--version"], 0) if cc_path else ""),
        make_path=make,
        make_version=(_read_version([make, "--version"], 0) if make else ""),
        python=site,
        python_version=f"{sys.version_info.major}.{sys.version_info.minor}."
                       f"{sys.version_info.micro}",
        gnu11_ok=gnu11_ok,
        gnu11_msg=gnu11_msg,
        sqlite_header=sqlite_h,
        sqlite_cli=sqlite_cli,
        sqlite_ok=sqlite_ok,
        sqlite_msg=sqlite_msg,
        pthread_ok=pthread_ok,
        pthread_msg=pthread_msg,
        lstopo=lstopo,
        hwloc_calc=hwloc_calc,
        hwloc_ok=bool(lstopo),
    )


def sqlite_install_hints() -> list[str]:
    """Likely SQLite development-package install commands for this Linux host.

    /etc/os-release is only a hint to put the matching command first; the
    alternatives stay visible because package names and tools differ across
    distributions (apt/dnf/pacman/zypper/apk/...).
    """
    entries = [
        (("debian", "ubuntu", "linuxmint", "pop", "raspbian", "kali"),
         "Debian/Ubuntu:  sudo apt-get install -y libsqlite3-dev sqlite3"),
        (("rhel", "fedora", "centos", "rocky", "almalinux", "ol", "amzn"),
         "Fedora/RHEL:    sudo dnf install -y sqlite-devel sqlite "
         "(older: sudo yum install -y sqlite-devel sqlite)"),
        (("arch", "manjaro", "endeavouros", "garuda"),
         "Arch/Manjaro:   sudo pacman -S --needed sqlite"),
        (("suse", "opensuse", "sles", "sled"),
         "openSUSE/SLES:  sudo zypper install -y sqlite3-devel sqlite3"),
        (("alpine",), "Alpine:         sudo apk add sqlite-dev sqlite"),
        (("gentoo", "funtoo"), "Gentoo:         sudo emerge dev-db/sqlite"),
        (("void",), "Void:           sudo xbps-install -S sqlite-devel sqlite"),
    ]
    ids: set[str] = set()
    try:
        for line in Path("/etc/os-release").read_text().splitlines():
            if "=" not in line:
                continue
            key, _, value = line.partition("=")
            if key.strip() not in ("ID", "ID_LIKE"):
                continue
            for token in value.strip().strip('"\'').split():
                ids.add(token.lower())
    except OSError:
        pass
    matched = [text for keys, text in entries if ids.intersection(keys)]
    others = [text for keys, text in entries if not ids.intersection(keys)]
    return matched + others


def _read_version(cmd: list[str], index: int) -> str:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    except (subprocess.SubprocessError, OSError):
        return ""
    lines = (proc.stdout or "").strip().splitlines()
    if not lines:
        return ""
    parts = lines[index].split()
    # "gcc (Ubuntu 13.3.0-...) 13.3.0" -> report the trailing version token
    return parts[-1] if parts else lines[index]


def probe_topology(include_ht: bool = False, max_groups: int = 32) -> Detected:
    """Ask gen_topology.py which strategies this host can support.

    This runs *before* any question is asked, so a broken generator (missing
    hwloc, unparsable lstopo XML, a topology it refuses) is reported as an
    environment problem instead of surfacing as a failed build after the user
    already confirmed a binding mode. `--list` writes no header; the JSON is the
    only thing on stdout.
    """
    if not TOPOLOGY_GEN.is_file():
        return Detected(ok=False, available=[], rejected={},
                        error=f"{TOPOLOGY_GEN.name} not found")
    cmd = [sys.executable, str(TOPOLOGY_GEN), "--list"]
    if include_ht:
        cmd.append("--ht")
    cmd += ["--max-groups", str(max_groups)]
    try:
        proc = subprocess.run(cmd, cwd=str(REPO), capture_output=True,
                              text=True, timeout=90)
    except (subprocess.SubprocessError, OSError) as exc:
        return Detected(ok=False, available=[], rejected={},
                        error=f"cannot run {TOPOLOGY_GEN.name}: {exc}")
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip().splitlines()
        return Detected(ok=False, available=[], rejected={},
                        error=detail[-1] if detail else
                        f"exit {proc.returncode}")
    try:
        payload = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        return Detected(ok=False, available=[], rejected={},
                        error=f"unparsable {TOPOLOGY_GEN.name} output: {exc}")

    available = [item for item in payload.get("available", [])
                 if item.get("strategy") in TOPOLOGY_STRATEGIES]
    if not available:
        return Detected(ok=False, available=[], rejected=payload.get("rejected", {}),
                        system=payload.get("system", {}),
                        error="no strategy produced a usable topology")
    return Detected(
        ok=True,
        available=available,
        rejected=payload.get("rejected", {}),
        system=payload.get("system", {}),
        default=payload.get("default"),
        error=None,
    )


def running_server() -> list[str]:
    """PIDs of a running hub. `make clean` runs killall, so warn before that."""
    pids = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        cmdline = _read(str(entry / "comm"), "") or ""
        if cmdline.startswith("local-taskerhub"):
            pids.append(entry.name)
    return pids


# ---------------------------------------------------------------------------
# config.ini analysis
# ---------------------------------------------------------------------------


def strip_inline_comment(value: str) -> str:
    """Drop a ' #...' / ' ;...' tail, matching config.c exactly."""
    for i, char in enumerate(value):
        if char in "#;" and i > 0 and value[i - 1].isspace():
            return value[:i].strip()
    return value.strip()


def unquote_config_value(value: str) -> str:
    """Strip one pair of matching surrounding quotes, like config.c."""
    n = len(value)
    if n >= 2 and ((value[0] == '"' and value[-1] == '"')
                   or (value[0] == "'" and value[-1] == "'")):
        return value[1:-1]
    return value


class ConfigProblem(Exception):
    pass


def parse_config(path: Path) -> Detected:
    """Parse config.ini with the same rules config.c enforces.

    Raises ConfigProblem with a message the user can act on. This deliberately
    mirrors config.c: [global] + [user:root] required, every required global
    key present (LT_RSS_INTERVAL is optional), positive integers only, unknown
    sections/keys fatal.
    """
    if not path.is_file():
        raise ConfigProblem(f"{path.name} does not exist")

    glob: dict[str, str] = {}
    users: dict[str, dict[str, str]] = {}
    misplaced_globals: list[str] = []
    pidclean_keys: set[str] = set()
    seen_pidclean = False
    pidclean_path_block = False
    gpu_config: dict[str, str] = {}
    section: str | None = None
    seen_global = False
    seen_root = False

    for lineno, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith(";"):
            continue
        if line.startswith("["):
            if "]" not in line:
                raise ConfigProblem(f"line {lineno}: section header missing ']'")
            name = line[1:line.index("]")].strip()
            pidclean_path_block = False
            if name == "global":
                section, seen_global = "global", True
            elif name.startswith("user:") and name[5:].strip():
                section = "user:" + name[5:].strip()
                users.setdefault(section[5:], {})
                if section[5:] == "root":
                    seen_root = True
            elif name == "pidclean.mpi":
                section = "pidclean.mpi"
                seen_pidclean = True
            elif name == "GPU.config":
                section = "GPU.config"
            else:
                raise ConfigProblem(
                    f"line {lineno}: unknown section '[{name}]' "
                    "(expected [global], [user:NAME], [GPU.config] or "
                    "[pidclean.mpi])")
            continue
        if "=" not in line:
            if section == "pidclean.mpi" and pidclean_path_block:
                # Multi-line path whitelist entry.
                continue
            raise ConfigProblem(f"line {lineno}: expected 'key = value', "
                                f"got '{line}'")
        key, _, value = line.partition("=")
        key = key.strip()
        value = strip_inline_comment(value)
        if not key:
            raise ConfigProblem(f"line {lineno}: empty key")
        if section is None:
            raise ConfigProblem(f"line {lineno}: key '{key}' appears before any "
                                "section")
        if section == "pidclean.mpi":
            pidclean_path_block = (key == "path")
            if key not in ("select", "timeout", "group", "path"):
                raise ConfigProblem(
                    f"line {lineno}: unknown key '{key}' in [pidclean.mpi]")
            if key == "select":
                sval = unquote_config_value(value)
                if not sval:
                    raise ConfigProblem(
                        f"line {lineno}: [pidclean.mpi] select must not be empty")
            elif key == "timeout":
                if not value.isdigit() or int(value) <= 0:
                    raise ConfigProblem(
                        f"line {lineno}: [pidclean.mpi] timeout must be a "
                        f"positive integer (got '{value}')")
            elif key == "group":
                if not value:
                    raise ConfigProblem(
                        f"line {lineno}: [pidclean.mpi] group must not be empty")
            pidclean_keys.add(key)
            continue
        if section == "GPU.config":
            if key not in ("GPU_ID", "GPU_MEMORY_POLICY", "GPU_OVERUSE_POLICY",
                           "GPU_MONITOR_INTERVAL"):
                raise ConfigProblem(
                    f"line {lineno}: unknown key '{key}' in [GPU.config]")
            if key == "GPU_ID":
                sval = unquote_config_value(value)
                if not sval:
                    raise ConfigProblem(
                        f"line {lineno}: [GPU.config] GPU_ID must not be empty")
                tokens = [tok.strip() for tok in sval.split(",")]
                if any(not tok.isdigit() for tok in tokens):
                    raise ConfigProblem(
                        f"line {lineno}: [GPU.config] GPU_ID must be a "
                        f"comma-separated list of GPU IDs (got '{value}')")
            elif key in ("GPU_MEMORY_POLICY", "GPU_OVERUSE_POLICY"):
                sval = unquote_config_value(value).lower()
                if sval not in ("increase", "kill"):
                    raise ConfigProblem(
                        f"line {lineno}: [GPU.config] {key} must be "
                        f"'increase' or 'kill' (got '{value}')")
            elif key == "GPU_MONITOR_INTERVAL":
                if not value.isdigit() or int(value) <= 0:
                    raise ConfigProblem(
                        f"line {lineno}: [GPU.config] GPU_MONITOR_INTERVAL must "
                        f"be a positive integer (got '{value}')")
            gpu_config[key] = value
            continue
        if section == "global":
            if key not in GLOBAL_KEYS:
                raise ConfigProblem(f"line {lineno}: unknown key '{key}' in "
                                    "[global]")
            glob[key] = value
        else:
            user = section[5:]
            # A [global] key accidentally written under [user:*] (an older
            # make.py appended missing globals at EOF, which lands in the last
            # user section). Keep its value for the proposal; patch_config_ini
            # will move the line into [global]. Never reject the file for it.
            if key in GLOBAL_KEYS:
                glob.setdefault(key, value)
                misplaced_globals.append(key)
                continue
            if key not in ("slots", "max_wall_time", "credential",
                           "gpu_memory"):
                raise ConfigProblem(
                    f"line {lineno}: unknown key '{key}' in [user:{user}]")
            if key in ("credential", "gpu_memory"):
                # Optional strings. credential is not inherited; gpu_memory
                # is inherited from [user:root] like slots/max_wall_time.
                if not unquote_config_value(value):
                    raise ConfigProblem(
                        f"line {lineno}: [user:{user}] {key} must not be "
                        "empty")
                users[user][key] = value
                continue
            if not value.isdigit() or int(value) <= 0:
                raise ConfigProblem(
                    f"line {lineno}: [user:{user}] {key} must be a positive "
                    f"integer (got '{value}')")
            users[user][key] = value

    if not seen_global:
        raise ConfigProblem("missing required section [global]")
    if not seen_root:
        raise ConfigProblem("missing required section [user:root]")
    if seen_pidclean:
        missing_pc = [k for k in ("select", "timeout", "group", "path")
                      if k not in pidclean_keys]
        if missing_pc:
            raise ConfigProblem("missing required key(s) in [pidclean.mpi]: "
                                + ", ".join(missing_pc))
    missing = [k for k in REQUIRED_GLOBAL_KEYS if k not in glob]
    if missing:
        raise ConfigProblem("missing required key(s) in [global]: "
                            + ", ".join(missing))
    for key in ("LT_SLOTS", "LT_MAX_WALL_TIME", "LT_FIRST_JOBID",
                "LT_MAXFINISHED", "LT_MAXCONN"):
        value = glob[key]
        if not value.isdigit() or int(value) <= 0:
            raise ConfigProblem(
                f"[global] {key} must be a positive integer (got '{value}')")
    if "LT_RSS_INTERVAL" in glob:
        value = glob["LT_RSS_INTERVAL"]
        if not value.isdigit() or int(value) < 0:
            raise ConfigProblem(
                "[global] LT_RSS_INTERVAL must be a non-negative integer "
                f"(got '{value}')")
    service_name = glob.get("LT_SERVICE_NAME", "")
    if not service_name:
        raise ConfigProblem("[global] LT_SERVICE_NAME must not be empty")
    if not users.get("root", {}).get("slots"):
        raise ConfigProblem("[user:root] must define 'slots'")

    # Resolve inheritance and caps exactly as config.c does, so the preview the
    # user confirms is what the server will actually use.
    root = users["root"]
    root_slots = int(root["slots"])
    root_wall = int(root.get("max_wall_time", glob["LT_MAX_WALL_TIME"]))
    g_slots = int(glob["LT_SLOTS"])
    g_wall = int(glob["LT_MAX_WALL_TIME"])
    clamped: list[str] = []

    if root_slots > g_slots:
        clamped.append(f"[user:root] slots {root_slots} -> {g_slots}")
        root_slots = g_slots
    if root_wall > g_wall:
        clamped.append(f"[user:root] max_wall_time {root_wall} -> {g_wall}")
        root_wall = g_wall

    effective: dict[str, Detected] = {}
    for name, values in users.items():
        if name == "root":
            effective[name] = Detected(slots=root_slots, max_wall_time=root_wall,
                                       explicit=True)
            continue
        slots = int(values.get("slots", root_slots))
        wall = int(values.get("max_wall_time", root_wall))
        if slots > g_slots:
            clamped.append(f"[user:{name}] slots {slots} -> {g_slots}")
            slots = g_slots
        if wall > g_wall:
            clamped.append(f"[user:{name}] max_wall_time {wall} -> {g_wall}")
            wall = g_wall
        effective[name] = Detected(slots=slots, max_wall_time=wall, explicit=True)

    return Detected(global_=glob, users=users, effective=effective,
                    clamped=clamped, misplaced_globals=misplaced_globals,
                    gpu_config=gpu_config)


# ---------------------------------------------------------------------------
# Proposals
# ---------------------------------------------------------------------------


def propose_slots(cpu: Detected, cpu_bind: bool,
                  topology_cpus: int | None = None) -> int:
    """Slot budget. With CPU binding a slot is glued to a core group, so the
    physical core count is the honest ceiling; otherwise jobs merely share the
    machine and the logical CPU count is the useful number.

    Once topology.h has been chosen, its own CPU count is the tighter truth:
    `--ht` with a wide grouping offers more CPUs than `cpu.physical`, and a
    host whose allowed cpuset omits some CPUs offers fewer.
    """
    base = (topology_cpus if cpu_bind and topology_cpus
            else cpu.physical if cpu_bind
            else cpu.logical)
    return max(1, base)


def propose_mode(cpu: Detected, cg: Detected, tc: Detected,
                 topo: Detected | None = None,
                 gpu: Detected | None = None,
                 gpu_choice: bool | None = None) -> tuple[str, list[str]]:
    """Pick the build mode that matches this host's cgroup backend.

    Deliberately conservative: CPU binding is never enabled automatically. It is
    an opt-in feature with prerequisites (hwloc for topology.h) and real
    operational caveats (see the MPI/cpuset notes in AGENTS.md), so the
    recommendation stays on the plain build and the binding modes are only
    reported as available. The cgroup backend, in contrast, *must* match the
    host or the server refuses to start, so that is what the proposal follows.
    GPU support is orthogonal to the mode. When an NVIDIA GPU is detected it
    is proposed as enabled (the interactive confirmation still asks, defaulting
    to yes); --no-gpu disables it and --gpu forces it on.
    """
    notes: list[str] = []

    def binding_note() -> None:
        if topo is not None and topo.ok:
            count = len(topo.available)
            notes.append(f"CPU binding is available ({count} grouping "
                         f"strateg{'y' if count == 1 else 'ies'} from "
                         f"{TOPOLOGY_GEN.name}); it is not enabled by default")
        elif not tc.hwloc_ok:
            notes.append("CPU binding is unavailable: hwloc/lstopo not installed")
        else:
            notes.append("CPU binding is unavailable: topology.h cannot be "
                         f"generated ({topo.error if topo else 'unknown reason'})")

    def gpu_note() -> None:
        if gpu is None:
            return
        names = ", ".join(f"GPU {d.index} {d.name} ({d.memory_total} MiB)"
                          for d in gpu.devices)
        if gpu_choice is True:
            if gpu.available:
                notes.append(f"GPU support enabled by --gpu: {names}")
            else:
                notes.append("GPU support forced on by --gpu, but no NVIDIA GPU "
                             f"was detected: {gpu.reason}")
        elif gpu_choice is False:
            if gpu.available:
                notes.append(f"GPU support disabled by --no-gpu (detected: "
                             f"{names})")
            else:
                notes.append(f"GPU support disabled by --no-gpu: {gpu.reason}")
        elif gpu.available:
            notes.append("GPU support proposed (default: yes) "
                         f"(detected {len(gpu.devices)} NVIDIA GPU(s): "
                         f"{names})")
        else:
            notes.append(f"GPU support unavailable: {gpu.reason}; building "
                         "the CPU-only variant")

    gpu_note()

    if not tc.gnu11_ok:
        notes.append("no working C compiler: nothing can be built")
        return "release", notes

    if cg.v2_usable:
        if not cg.v1_usable:
            notes.append("host is cgroups v2 only: a v1 build would fail at "
                         "server start")
        binding_note()
        return "release-v2", notes

    if cg.v1_usable:
        notes.append("host provides cgroups v1 (no unified hierarchy): a "
                     "CGROUP_V2 build would fail at server start")
        if not cg.cpu.writable or not cg.freezer.writable:
            notes.append("cgroup v1 controllers are not writable by this user; "
                         "the server needs root to use them")
        binding_note()
        return "release", notes

    notes.append("no usable cgroups controller found: a release build will "
                 "refuse to start; only the debug channel can run here")
    return "debug", notes


def propose_global_config(cpu: Detected, mode: str,
                          topology_cpus: int | None = None) -> dict[str, str]:
    cpu_bind = MODES[mode]["cpu_bind"]
    return {
        "LT_SERVICE_NAME": "intel_laptop",
        "LT_SLOTS": str(propose_slots(cpu, cpu_bind, topology_cpus)),
        "LT_MAX_WALL_TIME": "604800",
        "LT_FIRST_JOBID": "1000",
        "LT_LOGFILE_PATH": "./lt_log.txt",
        "LT_SQLITE_PATH": "./local-tasker.db",
        "LT_MAXFINISHED": "1000",
        "LT_MAXCONN": "1000",
        "LT_RSS_INTERVAL": "5",
    }


def propose_users(cpu: Detected, mode: str,
                  topology_cpus: int | None = None) -> dict[str, dict[str, str]]:
    slots = propose_slots(cpu, MODES[mode]["cpu_bind"], topology_cpus)
    per_user = max(1, min(10, slots))
    users = {"root": {"slots": str(per_user), "max_wall_time": "604800"}}
    current = os.environ.get("USER") or os.environ.get("LOGNAME")
    if current and current != "root":
        users[current] = {"slots": str(per_user)}
    return users


# ---------------------------------------------------------------------------
# Prompting
# ---------------------------------------------------------------------------


class Prompter:
    def __init__(self, assume_yes: bool):
        self.assume_yes = assume_yes
        self.interactive = sys.stdin.isatty() and not assume_yes

    def ask(self, question: str, default: str, valid: tuple[str, ...] = ()) -> str:
        if not self.interactive:
            print(f"  {question} [{default}] -> {default}")
            return default
        while True:
            suffix = f" [{default}]" if default else ""
            try:
                answer = input(f"  {question}{suffix}\n    > ").strip()
            except EOFError:
                print()
                return default
            if not answer:
                return default
            if valid and answer not in valid:
                print(f"    {style('please answer one of: ' + ', '.join(valid), YELLOW)}")
                continue
            return answer

    def ask_int(self, question: str, default: int, low: int = 1,
                high: int = 1000000) -> int:
        while True:
            raw = self.ask(question, str(default))
            try:
                value = int(raw)
            except ValueError:
                if not self.interactive:
                    return default
                print(f"    {style('enter a whole number', YELLOW)}")
                continue
            if not low <= value <= high:
                if not self.interactive:
                    return default
                print(f"    {style(f'enter a number between {low} and {high}', YELLOW)}")
                continue
            return value

    def ask_yes_no(self, question: str, default: bool) -> bool:
        raw = self.ask(question, "y" if default else "n", ("y", "n", "Y", "N"))
        return raw.lower() == "y"


def describe_mode(key: str, cpu: Detected, cg: Detected, tc: Detected,
                  topo: Detected | None = None) -> Detected:
    """Whether a mode can run here, and why not."""
    mode = MODES[key]
    reason = None
    if mode["debug"]:
        return Detected(key=key, runnable=True, reason=None)
    if not tc.gnu11_ok:
        reason = "no C compiler"
    elif mode["cpu_bind"] and not (topo is not None and topo.ok):
        # The binding build compiles #include "topology.h", so a working
        # generator is a hard prerequisite -- not just hwloc being installed.
        reason = (f"topology.h cannot be generated ({topo.error})" if topo is not None
                  and topo.error else "hwloc/lstopo not installed (needed for topology.h)")
    elif mode["cgroup_v2"] and not cg.v2_usable:
        reason = "no unified cgroup v2 hierarchy on this host"
    elif not mode["cgroup_v2"] and not cg.v1_usable:
        reason = "no cgroups v1 controllers on this host"
    return Detected(key=key, runnable=reason is None, reason=reason)


# ---------------------------------------------------------------------------
# Output files
# ---------------------------------------------------------------------------


def read_build_config(path: Path) -> dict[str, str]:
    """Read the values make.py previously recorded in build-config.mk.

    The topology choice is needed here: it must survive a re-run.
    """
    values: dict[str, str] = {}
    if not path.is_file():
        return values
    for line in path.read_text(errors="replace").splitlines():
        m = re.match(r"\s*LT_DEFAULT_TOPOLOGY(_HT)?\s*:?=\s*(\S+)", line)
        if m:
            values["ht" if m.group(1) else "strategy"] = m.group(2)
            continue
        m = re.match(r"\s*LT_DEFAULT_PID_CLEANER\s*:?=\s*(\S+)", line)
        if m:
            values["pid_cleaner"] = m.group(1)
            continue
        m = re.match(r"\s*LT_DEFAULT_GPU\s*:?=\s*(\S+)", line)
        if m:
            values["gpu"] = m.group(1)
    return values


def write_build_config(mode: str, cpu: Detected, cg: Detected, tc: Detected,
                       path: Path, dry_run: bool,
                       topology: tuple[str, bool] | None = None,
                       pid_cleaner: bool = False,
                       gpu: Detected | None = None,
                       gpu_enabled: bool | None = None) -> bool:
    if gpu_enabled is None:
        gpu_enabled = bool(gpu is not None and gpu.available)
    pid_cleaner_state = "enabled" if pid_cleaner else "disabled (default)"
    if gpu_enabled:
        if gpu is not None and gpu.available:
            devices = ", ".join(
                f"GPU {d.index} {d.name} ({d.memory_total} MiB)"
                for d in gpu.devices)
            gpu_state = f"enabled ({len(gpu.devices)} NVIDIA GPU(s) detected: {devices})"
        else:
            gpu_state = ("enabled (forced; no NVIDIA GPU detected at "
                         "configure time)")
    else:
        if gpu is not None and gpu.available:
            gpu_state = "disabled (user chose CPU-only)"
        elif gpu is not None:
            gpu_state = f"disabled (no NVIDIA GPU detected: {gpu.reason})"
        else:
            gpu_state = "disabled"
    body = f"""\
# build-config.mk — GENERATED by make.py. Do not edit.
#
# Regenerate with:  ./make.py
#
# This file only supplies *defaults*. The Makefile keeps the compilation rules
# and switch semantics, and anything passed on the command line still wins, so
# these all work regardless of what is recorded here:
#
#     make                  # use the defaults below
#     make DEBUG=1          # non-root test channel
#     make DEBUG=0          # force a release build
#     make CGROUP_V2=0      # force cgroups v1
#     make LT_CPU_BIND=1    # enable CPU binding
#     make PID_CLEANER=1    # enable MPI PID Cleaner (or 0 to compile it out)
#     make GPU=0            # force CPU-only build (make GPU=1 forces GPU on)
#
# Delete this file and a plain `make` still works (release, cgroups v1, no
# binding, no MPI PID Cleaner, GPU off). Nothing here is re-detected during a
# build.

# Confirmed with make.py on {time.strftime("%Y-%m-%d %H:%M:%S")}
# Host: {cpu.logical} logical CPUs ({cpu.physical} cores, {cpu.numa_nodes} NUMA
#       nodes, SMT {'on' if cpu.smt else 'off'}), cgroups {cg.effective},
#       cc {tc.cc_version or 'unknown'}
# Mode: {MODES[mode]['label']}
# GPU support: {gpu_state}
# MPI PID Cleaner: {pid_cleaner_state}

LT_DEFAULT_DEBUG      := {MODES[mode]['debug']}
LT_DEFAULT_CGROUP_V2  := {MODES[mode]['cgroup_v2']}
LT_DEFAULT_CPU_BIND   := {MODES[mode]['cpu_bind']}
LT_DEFAULT_PID_CLEANER := {1 if pid_cleaner else 0}
LT_DEFAULT_GPU := {1 if gpu_enabled else 0}
"""

    if topology is not None:
        strategy, include_ht = topology
        body += f"""
# topology.h is regenerated by make.py from this choice, so a re-run keeps the
# same CPU layout instead of falling back to the automatic strategy order.
LT_DEFAULT_TOPOLOGY    := {strategy}
LT_DEFAULT_TOPOLOGY_HT := {1 if include_ht else 0}
"""

    body += """
# Fallbacks applied by the Makefile when a variable is not set on the command
# line (also used when this file is absent).
DEBUG      ?= $(LT_DEFAULT_DEBUG)
CGROUP_V2  ?= $(LT_DEFAULT_CGROUP_V2)
LT_CPU_BIND ?= $(LT_DEFAULT_CPU_BIND)
PID_CLEANER ?= $(LT_DEFAULT_PID_CLEANER)
GPU ?= $(LT_DEFAULT_GPU)
"""
    if dry_run:
        info(f"would write {path.name} (mode: {mode})")
        return False
    path.write_text(body)
    return True


def quote_config_string(value: str) -> str:
    """Keep an already-quoted string as-is, otherwise quote it."""
    text = value.strip()
    if len(text) >= 2 and text[0] == text[-1] and text[0] in "\"'":
        return text
    return f'"{text}"'


def gpu_section_lines(gpu: Detected | None, gpu_enabled: bool) -> list[str]:
    """Render the optional GPU section; empty when GPU support is disabled."""
    if not gpu_enabled:
        return []
    lines = [
        "# ---- GPU scheduling (optional) --------------------------------------------",
        "# Optional GPU settings. GPU_ID is a comma-separated list of LocalTasker",
        "# GPU IDs; omit it to auto-detect all available NVIDIA GPUs. Quotes are",
        "# optional. GPU_MEMORY_POLICY is increase (allow overage and charge it) or",
        "# kill (terminate the job). GPU_MONITOR_INTERVAL is seconds between memory",
        "# samples (default: 20).",
    ]
    gpu_ids = []
    if gpu is not None and gpu.available:
        gpu_ids = [str(dev.index) for dev in gpu.devices]
    body = ["[GPU.config]"]
    if gpu_ids:
        body.append(f'GPU_ID = "{",".join(gpu_ids)}"')
    else:
        # No GPU detected (forced build): keep the auto-detect decision visible.
        body.append("GPU_MEMORY_POLICY = increase")
        body.append("GPU_MONITOR_INTERVAL = 20")
        if gpu is not None:
            body.append(f"# GPU_ID omitted: no NVIDIA GPU detected ({gpu.reason})")
        else:
            body.append('# GPU_ID = "0"')
        return lines + body
    body += [
        "GPU_MEMORY_POLICY = increase",
        "GPU_MONITOR_INTERVAL = 20",
    ]
    return lines + body


def pidclean_section_lines(pid_cleaner: bool) -> list[str]:
    """Render the optional MPI PID Cleaner section; empty when disabled."""
    if not pid_cleaner:
        return []
    return [
        "# ---- MPI PID Cleaner (optional) --------------------------------------------",
        "# Optional background scanner for MPI launcher processes. It scans",
        "# processes matching select= (pgrep regex) whose owner belongs to group=,",
        "# whose executable matches path=, verifies via LocalTasker cgroups that",
        "# they belong to a job, and cleans up unowned process trees after",
        "# timeout= seconds. An empty path list disables the cleaner at runtime.",
        "[pidclean.mpi]",
        'select = "mpiexec|mpirun"',
        "timeout = 300",
        "group = students",
        "path =",
        "    /opt/intel/oneapi/mpi/2021.6.0/bin/mpiexec.hydra",
    ]


def render_config_ini(glob: dict[str, str], users: dict[str, dict[str, str]],
                      cpu: Detected,
                      gpu: Detected | None = None,
                      gpu_enabled: bool | None = None,
                      pid_cleaner: bool = False) -> str:
    def comment(key: str) -> str:
        return {
            "LT_SERVICE_NAME": "Service name shown in the job-list header "
                               "(required, must not be empty).",
            "LT_SLOTS": f"Maximum concurrent job slots system-wide "
                        f"({cpu.logical} logical CPUs detected).",
            "LT_MAX_WALL_TIME": "Per-job wall-time cap in seconds (604800 = 7 days).",
            "LT_FIRST_JOBID": "First job ID assigned on a fresh database.",
            "LT_LOGFILE_PATH": "Per-job audit log file (one line per started job); must be a file, not a directory.",
            "LT_SQLITE_PATH": "SQLite database with the queue and finished jobs.",
            "LT_MAXFINISHED": "How many finished jobs to keep listed.",
            "LT_MAXCONN": "Maximum concurrent client connections.",
            "LT_RSS_INTERVAL": "RSS sampling interval in seconds for the "
                               "resource monitor; 0 disables sampling.",
        }[key]

    lines = [
        "# LocalTasker configuration",
        "#",
        "# Generated by make.py. The server reads this file at startup, before any",
        "# job is scheduled and before per-user limits are applied. Environment",
        "# variables are deliberately NOT consulted for these settings.",
        "#",
        "# Point the server at another file with:  local-taskerhub --config PATH",
        "# Relative paths resolve against the directory holding this file,",
        "# not the server's working directory.",
        "#",
        "# Validated by:  ./tools/config-selftest.sh",
        "",
        "[global]",
    ]
    for key in GLOBAL_KEYS:
        lines.append(f"# {comment(key)}")
        lines.append(f"{key} = {glob[key]}")
        lines.append("")
    if gpu_enabled is None:
        gpu_enabled = bool(gpu is not None and gpu.available)
    gpu_block = gpu_section_lines(gpu, gpu_enabled)
    if gpu_block:
        lines += gpu_block
        lines.append("")
    pid_block = pidclean_section_lines(pid_cleaner)
    if pid_block:
        lines += pid_block
        lines.append("")
    lines += [
        "# [user:root] is required. It holds root's own limits AND is the default",
        "# template for every user without an explicit [user:NAME] section.",
        "# A user value above the matching global cap is clamped to it.",
        "[user:root]",
    ]
    root = users["root"]
    lines.append(f"slots = {root['slots']}")
    if "max_wall_time" in root:
        lines.append(f"max_wall_time = {root['max_wall_time']}")
    if "credential" in root:
        lines.append(f"credential = {root['credential']}")
    if "gpu_memory" in root:
        lines.append(f"gpu_memory = {quote_config_string(root['gpu_memory'])}")
    else:
        lines += [
            "# Optional per-GPU memory quota for this user (inherited by users",
            "# without their own gpu_memory). Units G or M, using GPU ID as index;",
            "# format follows CUDA_MPS_PINNED_DEVICE_MEM_LIMIT, e.g.:",
            '# gpu_memory = "0=8G,1=12G"',
        ]
    for name, values in users.items():
        if name == "root":
            continue
        lines += ["", f"[user:{name}]"]
        if "slots" in values:
            lines.append(f"slots = {values['slots']}")
        if "max_wall_time" in values:
            lines.append(f"max_wall_time = {values['max_wall_time']}")
        if "credential" in values:
            lines.append(f"credential = {values['credential']}")
        if "gpu_memory" in values:
            lines.append(f"gpu_memory = {quote_config_string(values['gpu_memory'])}")
    lines.append("")
    return "\n".join(lines)


def _active_section_start(lines: list[str], name: str) -> int | None:
    target = f"[{name}]"
    for pos, line in enumerate(lines):
        if line.strip() == target:
            return pos
    return None


def _commented_section_start(lines: list[str], name: str) -> int | None:
    pattern = re.compile(r"#\s*\[" + re.escape(name) + r"\]")
    for pos, line in enumerate(lines):
        if pattern.fullmatch(line.strip()):
            return pos
    return None


def _section_block_range(lines: list[str], name: str) -> tuple[int, int] | None:
    """Range of an optional section block, including its leading doc comment."""
    header = None
    active = _active_section_start(lines, name)
    if active is not None:
        header = active
    else:
        header = _commented_section_start(lines, name)
    if header is None:
        return None
    start = header
    while start > 0 and lines[start - 1].strip().startswith("#"):
        start -= 1
    if active is not None:
        end = active + 1
        while end < len(lines):
            stripped = lines[end].strip()
            if not stripped or stripped.startswith("[") \
                    or stripped.startswith("# ----"):
                break
            end += 1
    else:
        end = header + 1
        while end < len(lines):
            raw = lines[end]
            stripped = raw.strip()
            if not stripped or not stripped.startswith("#") \
                    or stripped.startswith("# ----"):
                break
            content = re.sub(r"^(\s*)#\s?", r"\1", raw, count=1)
            cstrip = content.strip()
            if "=" not in cstrip \
                    and not re.match(r"^\s*#\s{2,}\S", raw):
                break
            end += 1
    return start, end


def _uncomment_section(lines: list[str], name: str) -> bool:
    """Activate a commented-out optional section, restoring its key lines."""
    start = _commented_section_start(lines, name)
    if start is None:
        return False
    lines[start] = re.sub(r"^(\s*)#\s?", r"\1", lines[start], count=1)
    idx = start + 1
    while idx < len(lines):
        raw = lines[idx]
        stripped = raw.strip()
        if not stripped or not stripped.startswith("#"):
            break
        content = re.sub(r"^(\s*)#\s?", r"\1", raw, count=1)
        cstrip = content.strip()
        if "=" not in cstrip and not re.match(r"^\s*#\s{2,}\S", raw):
            break
        lines[idx] = content
        idx += 1
    return True


def _delete_block(lines: list[str], start: int, end: int) -> None:
    del lines[start:end]
    if 0 < start < len(lines) and not lines[start - 1].strip() \
            and not lines[start].strip():
        del lines[start]


def _normalize_optional_sections(lines: list[str],
                                  gpu_block: list[str],
                                  pid_block: list[str]) -> None:
    """Keep only enabled optional sections, placed before the first user section.

    Disabled features are deleted outright (no commented-out block is left in
    the file). Existing enabled settings are preserved verbatim, just moved so
    both optional sections precede the user sections.
    """
    blocks: list[list[str]] = []
    for name, enabled, generated in (
            ("GPU.config", bool(gpu_block), gpu_block),
            ("pidclean.mpi", bool(pid_block), pid_block)):
        found = _section_block_range(lines, name)
        if found is not None:
            start, end = found
            existing = list(lines[start:end])
            if enabled:
                if _commented_section_start(existing, name) is not None:
                    _uncomment_section(existing, name)
                blocks.append(existing)
            _delete_block(lines, start, end)
        elif enabled:
            blocks.append(list(generated))

    if not blocks:
        return
    insert_at = len(lines)
    for pos, line in enumerate(lines):
        if line.strip().startswith("[user:"):
            insert_at = pos
            # Keep the user section's leading documentation attached to it:
            # insert before that comment block, not between it and the header.
            while insert_at > 0 \
                    and lines[insert_at - 1].strip().startswith("#"):
                insert_at -= 1
            break
    for block in blocks:
        lines[insert_at:insert_at] = block + [""]
        insert_at += len(block) + 1


def patch_config_ini(text: str, glob: dict[str, str],
                     users: dict[str, dict[str, str]],
                     gpu: Detected | None = None,
                     gpu_enabled: bool | None = None,
                     pid_cleaner: bool = False) -> str:
    """Update values in place, preserving the user's comments and layout.

    Regenerating the whole file would throw away any notes an operator added,
    which is exactly the "unintended overwrite" to avoid. Only the values that
    actually change are rewritten; sections or keys that are missing get
    appended to the right place.
    """
    lines = text.splitlines()
    out: list[str] = []
    section: str | None = None
    seen_user: dict[str, set[str]] = {}
    pending_glob = dict(glob)

    def rebuild(line: str, key: str, value: str) -> str:
        """Rewrite only the value, keeping key/separator spacing and comment."""
        eq = line.index("=")
        head = line[: eq + 1]
        tail = line[eq + 1:]
        # Leading whitespace after '=' is part of the file's alignment.
        pad = tail[: len(tail) - len(tail.lstrip())]
        comment = ""
        gap = " "
        for pos, char in enumerate(tail):
            if char in "#;" and pos > 0 and tail[pos - 1].isspace():
                comment = tail[pos:]
                lead = len(tail[:pos]) - len(tail[:pos].rstrip())
                gap = tail[pos - lead: pos]
                break
        keep = f"{gap}{comment.lstrip()}" if comment.strip() else ""
        return f"{head}{pad}{value}{keep}"

    idx = 0
    while idx < len(lines):
        line = lines[idx]
        stripped = line.strip()
        if stripped.startswith("[") and "]" in stripped:
            section = stripped[1:stripped.index("]")].strip()
            out.append(line)
            idx += 1
            continue
        if ("=" not in stripped or stripped.startswith("#")
                or stripped.startswith(";")):
            out.append(line)
            idx += 1
            continue

        key = stripped.split("=", 1)[0].strip()
        if section == "global" and key in glob:
            pending_glob.pop(key, None)
            out.append(rebuild(line, key, glob[key]))
        elif section and section.startswith("user:"):
            # Move a misplaced [global] key out of the user section; leaving
            # it here makes config.c reject the file as "unknown key ... in
            # [user:NAME]". pending_glob keeps it, so it is re-inserted inside
            # [global] below.
            if key in glob:
                idx += 1
                continue
            user = section[5:].strip()
            wanted = users.get(user, {})
            if key in wanted:
                seen_user.setdefault(user, set()).add(key)
                out.append(rebuild(line, key, wanted[key]))
            else:
                out.append(line)
        else:
            out.append(line)
        idx += 1

    # Append global keys that the file was missing (config.c would reject it,
    # but a partially written file is easier to inspect than a refusal).
    # They MUST go inside [global]: appending to the end of the file put them
    # in whatever user section happened to be last ("unknown key
    # 'LT_RSS_INTERVAL' in [user:test1]"), because an INI key belongs to the
    # section that precedes it.
    missing_glob = [k for k in GLOBAL_KEYS if k in pending_glob]
    if missing_glob:
        new_glob = [f"{key} = {pending_glob[key]}" for key in missing_glob]
        header_at = None
        for pos, line in enumerate(out):
            if line.strip() == "[global]":
                header_at = pos
                break
        if header_at is None:
            # No [global] at all: it has to be the first section in the file.
            out = ["[global]"] + new_glob + [""] + out
        else:
            # Insert after the last key/value line of [global], i.e. just
            # before the next section header (or a blank line that ends it).
            insert_at = header_at + 1
            pos = insert_at
            while pos < len(out):
                stripped = out[pos].strip()
                if stripped.startswith("["):
                    break
                if stripped and "=" in stripped and not stripped.startswith(("#", ";")):
                    insert_at = pos + 1
                pos += 1
            for offset, line in enumerate(new_glob):
                out.insert(insert_at + offset, line)

    # Append missing user keys inside their own section, or the whole section.
    existing_users = set()
    for line in out:
        stripped = line.strip()
        if stripped.startswith("[user:") and "]" in stripped:
            existing_users.add(stripped[6:stripped.index("]")].strip())
    for name, values in users.items():
        missing = [k for k in values
                   if k not in seen_user.get(name, set())]
        if name not in existing_users:
            out += ["", f"[user:{name}]"]
            out += [f"{k} = {values[k]}" for k in values]
            continue
        if not missing:
            continue
        # Insert right after the section header block of that user.
        header = f"[user:{name}]"
        for pos, line in enumerate(out):
            if line.strip() == header:
                insert_at = pos + 1
                while (insert_at < len(out)
                       and "=" in out[insert_at]
                       and not out[insert_at].strip().startswith("#")):
                    insert_at += 1
                for offset, key in enumerate(missing):
                    out.insert(insert_at + offset, f"{key} = {values[key]}")
                break

    # Optional sections follow the build choices: an enabled feature is written
    # active before the user sections, a disabled one is removed from the file
    # entirely (no commented-out template is left behind).
    if gpu_enabled is None:
        gpu_enabled = bool(gpu is not None and gpu.available)
    _normalize_optional_sections(
        out,
        gpu_section_lines(gpu, bool(gpu_enabled)),
        pidclean_section_lines(pid_cleaner),
    )

    return "\n".join(out) + "\n"


def write_config_ini(path: Path, content: str, dry_run: bool) -> bool:
    if dry_run:
        info(f"would write {path.name}")
        return False
    if path.exists():
        backup = path.with_name(path.name + ".bak")
        shutil.copy2(path, backup)
        info(f"previous {path.name} backed up to {backup.name}")
    path.write_text(content)
    return True


def generate_topology(mode: str, strategy: str, include_ht: bool,
                      dry_run: bool) -> bool:
    """Write topology.h through gen_topology.py for binding builds.

    The strategy was already validated by probe_topology(), so a failure here is
    a real error (permissions, a concurrent edit, hwloc disappearing) rather
    than a missing prerequisite: it is reported and aborts the build.
    """
    if not MODES[mode]["cpu_bind"]:
        return True
    if not TOPOLOGY_GEN.is_file():
        bad(f"{TOPOLOGY_GEN.name} not found: cannot generate topology.h")
        return False
    cmd = [sys.executable, str(TOPOLOGY_GEN), strategy,
           "--output", str(TOPOLOGY_H)]
    if include_ht:
        cmd.append("--ht")
    if dry_run:
        info(f"would run {TOPOLOGY_GEN.name} {strategy}"
             f"{' --ht' if include_ht else ''} -> topology.h")
        return True
    proc = subprocess.run(cmd, cwd=str(REPO), capture_output=True, text=True)
    if proc.returncode != 0:
        bad("topology.h generation failed")
        for line in (proc.stdout + proc.stderr).strip().splitlines()[-6:]:
            info(line)
        return False
    summary = [ln for ln in proc.stdout.strip().splitlines()
               if ln.startswith("NUMA nodes") or ln.startswith("Generated")]
    ok(f"topology.h generated ({'; '.join(summary) if summary else 'ok'})")
    return True


# ---------------------------------------------------------------------------
# Reporting
# ---------------------------------------------------------------------------


def print_report(cpu: Detected, cg: Detected, tc: Detected,
                 cfg: Detected | None, cfg_error: str | None,
                 proposal: str, notes: list[str],
                 topo: Detected | None = None,
                 gpu: Detected | None = None,
                 gpu_enabled: bool | None = None) -> None:
    heading("Environment")
    print(f"  CPU topology   {cpu.logical} logical CPUs, {cpu.physical} physical "
          f"cores, {cpu.numa_nodes} NUMA node(s), "
          f"SMT {'on' if cpu.smt else 'off'}"
          f"  {style('(' + cpu.source + ')', DIM)}")
    if cpu.get("cache_counts"):
        c = cpu.cache_counts
        print(f"                 caches: L1 {c['L1']}, L2 {c['L2']}, L3 {c['L3']}")

    v2_mark = "yes" if cg.v2_usable else ("present but no cpu controller"
                                          if cg.v2_available else "no")
    print(f"  cgroups v2     {v2_mark}"
          + (f"  controllers: {' '.join(cg.v2_controllers)}"
             if cg.v2_controllers else ""))
    print(f"  cgroups v1     cpu={'yes' if cg.cpu.exists else 'no'}"
          f"{'(w)' if cg.cpu.writable else ''}"
          f"  freezer={'yes' if cg.freezer.exists else 'no'}"
          f"{'(w)' if cg.freezer.writable else ''}"
          f"  cpuset={'yes' if cg.cpuset.exists else 'no'}")
    print(f"  usable backend {cg.effective}"
          + ("" if cg.is_root else
             f"  {style('(not root: writability checked as an unprivileged user)', DIM)}"))

    print(f"  compiler       {tc.cc} {tc.cc_version or '?'}"
          f"{'' if tc.gnu11_ok else style('  (cannot compile)', RED)}")
    print(f"  make           {tc.make_version or 'not found'}")
    print(f"  python3        {tc.python_version}")
    print(f"  sqlite3        headers {'yes' if tc.sqlite_header else 'no'}, "
          f"link {'yes' if tc.sqlite_ok else 'no'}, "
          f"cli {'yes' if tc.sqlite_cli else 'no'}"
          + ("" if tc.sqlite_ok else f"  {style(tc.sqlite_msg, RED)}"))
    print(f"  hwloc          lstopo {'yes' if tc.lstopo else 'no'}, "
          f"hwloc-calc {'yes' if tc.hwloc_calc else 'no'}")
    if gpu is not None:
        if gpu.available:
            print(f"  GPU            available — {len(gpu.devices)} NVIDIA "
                  f"device(s) via {gpu.tool}")
            for dev in gpu.devices:
                print(f"                 GPU {dev.index}: {dev.name}, "
                      f"{dev.memory_total} MiB total")
        else:
            print(f"  GPU            {style('unavailable', YELLOW)} — "
                  f"{gpu.reason}")
        if gpu_enabled is not None:
            if gpu_enabled and gpu.available:
                origin = "enabled"
            elif gpu_enabled:
                origin = "enabled (forced, no GPU detected)"
            elif gpu.available:
                origin = "disabled"
            else:
                origin = "disabled, CPU-only build"
            print(f"  GPU build      {origin}")
    if topo is not None:
        if topo.ok:
            strategies = ", ".join(
                f"{item['strategy']} ({item['groups']} groups)"
                for item in topo.available)
            print(f"  topology.h     generatable — {strategies}")
        else:
            print(f"  topology.h     {style('not generatable', RED)} — {topo.error}")
            if topo.rejected:
                worst = next(iter(topo.rejected.items()))
                info(f"e.g. {worst[0]}: {worst[1]}")

    pids = running_server()
    if pids:
        warn(f"a hub is running (pid {', '.join(pids)}): `make clean` kills it")

    heading("config.ini")
    if cfg is None:
        warn(f"not usable: {cfg_error or 'file not found'}")
        info("a new one will be proposed")
    else:
        ok(f"valid — {len(cfg.users)} user section(s), "
           f"LT_SLOTS={cfg.global_['LT_SLOTS']}")
        for name, eff in cfg.effective.items():
            suffix = "  (template for unlisted users)" if name == "root" else ""
            print(f"        {name:<12} slots {eff.slots:>3} / "
                  f"wall {eff.max_wall_time}s{suffix}")
        for line in cfg.clamped:
            warn(f"clamped: {line}")

    heading("Build modes")
    for key in MODE_ORDER:
        state = describe_mode(key, cpu, cg, tc, topo)
        mark = style("*", GREEN) if key == proposal else " "
        if state.runnable:
            print(f"  {mark} {key:<16} {MODES[key]['label']}")
            info(MODES[key]["desc"])
        else:
            print(f"    {key:<16} {style('unavailable', DIM)} — {state.reason}")

    if notes:
        heading("Notes")
        for line in notes:
            print(f"  - {line}")

# ---------------------------------------------------------------------------
# Interactive confirmation
# ---------------------------------------------------------------------------


def confirm_gpu(prompter: Prompter, gpu: Detected, default: bool,
                cli_choice: bool | None) -> bool:
    """Ask whether the GPU-enabled build should be installed.

    Detection only decides what to propose: when an NVIDIA GPU is present the
    default is yes, but the user can still decline and get the CPU-only build.
    --gpu / --no-gpu skip the question, and a host without a detected GPU is
    never offered (or forced unless --gpu was given).
    """
    heading("GPU support")
    if gpu.available:
        names = ", ".join(f"GPU {d.index} {d.name} ({d.memory_total} MiB)"
                          for d in gpu.devices)
        info(f"Detected {len(gpu.devices)} NVIDIA GPU(s): {names}")
    else:
        info(f"No NVIDIA GPU detected: {gpu.reason}")
    if cli_choice is not None:
        choice = cli_choice
        print(f"  Enable GPU support? {'yes' if choice else 'no'} "
              "(from command line)")
    elif not gpu.available:
        choice = False
        info("GPU support: disabled (no NVIDIA GPU detected)")
        return choice
    else:
        choice = prompter.ask_yes_no("Enable GPU support? (default: yes)", default)
    info(f"GPU support: {'enabled' if choice else 'disabled'}")
    return choice


def confirm_pid_cleaner(prompter: Prompter, default: bool,
                        cli_choice: bool | None) -> bool:
    """Ask whether the optional MPI PID Cleaner should be compiled in.

    Default is always no (safe: the cleaner terminates unowned MPI launchers);
    only --pid-clean forces it on.
    """
    heading("MPI PID Cleaner")
    info("Optional background scanner that cleans up MPI launchers not owned "
         "by a LocalTasker job.")
    if cli_choice is not None:
        choice = cli_choice
        print(f"  Enable MPI PID Cleaner? {'yes' if choice else 'no'} "
              "(from command line)")
    else:
        choice = prompter.ask_yes_no(
            "Enable MPI PID Cleaner? (default: no)", False)
    info(f"MPI PID Cleaner: {'enabled' if choice else 'disabled'}")
    return choice


def confirm_build_mode(prompter: Prompter, proposal: str, cpu: Detected,
                       cg: Detected, tc: Detected,
                       topo: Detected | None = None) -> str:
    heading("Build mode")
    runnable = [k for k in MODE_ORDER
                if describe_mode(k, cpu, cg, tc, topo).runnable]
    if not runnable:
        bad("no build mode can run on this host")
        raise SystemExit(1)
    if proposal not in runnable:
        proposal = runnable[0]
    if not prompter.interactive:
        print(f"  using {proposal}")
        return proposal

    for idx, key in enumerate(runnable, 1):
        star = style(" (recommended)", GREEN) if key == proposal else ""
        opt = ""
        if MODES[key]["cpu_bind"] and key != proposal:
            opt = style("  [opt-in feature]", DIM)
        print(f"  {idx}. {key:<16} {MODES[key]['label']}{star}{opt}")
    default_index = runnable.index(proposal) + 1
    raw = prompter.ask("Choose a build mode by number", str(default_index),
                       tuple(str(i) for i in range(1, len(runnable) + 1)))
    return runnable[int(raw) - 1]


def topology_choice_cpus(topo: Detected, topo_ht: Detected | None,
                         strategy: str, include_ht: bool) -> int | None:
    """How many CPUs the chosen topology.h will actually offer as groups.

    This is what bounds the slot budget: with CPU binding one slot takes one
    CPU, so more slots than groups can simply never run concurrently.
    """
    probe = topo_ht if (include_ht and topo_ht is not None and topo_ht.ok) else topo
    for item in probe.available:
        if item["strategy"] == strategy:
            return item["cpus"]
    return None


def confirm_topology(prompter: Prompter, topo: Detected,
                     topo_ht: Detected | None, cpu: Detected,
                     previous: dict[str, str],
                     strategy_arg: str | None, ht_arg: bool | None
                     ) -> tuple[str, bool]:
    """Choose how topology.h groups cores, for a CPU-binding build.

    The generator is run once here, before anything is written, so a host where
    it cannot produce a topology is caught at configuration time. Only
    strategies the generator itself validated are offered.
    """
    heading("CPU topology (topology.h)")

    prev_strategy = previous.get("strategy")
    prev_ht = previous.get("ht") == "1"
    include_ht = prev_ht if ht_arg is None else ht_arg
    probe = topo_ht if (include_ht and topo_ht is not None) else topo

    if include_ht and not cpu.smt:
        # Recording SMT=1 on a host without SMT would describe a topology that
        # does not exist, and every later run would keep asking for it.
        if ht_arg:
            warn("--ht ignored: this host reports no SMT siblings")
        include_ht = False
        probe = topo

    if not probe.ok:
        # Only reachable when --ht was forced onto a host whose SMT variant
        # fails; the plain variant is known to work here.
        warn(f"SMT-inclusive topology unavailable: {probe.error}")
        info("falling back to one PU per core")
        include_ht = False
        probe = topo

    available = {item["strategy"]: item for item in probe.available}
    offered = [s for s in TOPOLOGY_ORDER if s in available]
    if not offered:
        bad("no grouping strategy is available on this host")
        raise SystemExit(1)

    default = strategy_arg or (prev_strategy if prev_strategy in available
                               else probe.default or offered[0])

    for idx, strategy in enumerate(offered, 1):
        item = available[strategy]
        star = style(" (default)", GREEN) if strategy == default else ""
        print(f"  {idx}. {strategy:<8} {item['groups']:>3} group(s), "
              f"{item['cpus']:>3} CPU(s) total"
              f"  {style(TOPOLOGY_STRATEGIES[strategy], DIM)}{star}")
    for strategy, reason in probe.rejected.items():
        print(f"     {strategy:<8} {style('unavailable', DIM)} — {reason}")

    if strategy_arg:
        if strategy_arg not in available:
            bad(f"--topology {strategy_arg} is not available on this host")
            raise SystemExit(1)
        strategy = strategy_arg
        print(f"  using {strategy} (from --topology)")
    else:
        raw = prompter.ask("Choose a grouping strategy by number or name",
                           str(offered.index(default) + 1),
                           tuple(str(i) for i in range(1, len(offered) + 1))
                           + tuple(offered))
        strategy = offered[int(raw) - 1] if raw.isdigit() else raw

    if cpu.smt and ht_arg is None:
        include_ht = prompter.ask_yes_no(
            "Include SMT siblings in each group?", include_ht)
    info(f"{strategy}{' with SMT siblings' if include_ht else ', one PU per core'}"
         f" -> topology.h")
    return strategy, include_ht


def confirm_global_config(prompter: Prompter, proposal: dict[str, str],
                          existing: dict[str, str] | None) -> dict[str, str]:
    heading("Server configuration ([global] in config.ini)")
    result = {}
    for key in GLOBAL_KEYS:
        current = existing.get(key) if existing else None
        default = current if current else proposal[key]
        if key in ("LT_LOGFILE_PATH", "LT_SQLITE_PATH", "LT_SERVICE_NAME"):
            result[key] = prompter.ask(
                f"{key}" + ("  (existing value kept unless you type another)"
                            if current else ""), default)
        else:
            result[key] = str(prompter.ask_int(
                f"{key}" + ("  (existing value)" if current else ""),
                int(default), 1,
                8192 if key in ("LT_SLOTS", "LT_MAXCONN") else 1000000000))
    return result


def confirm_users(prompter: Prompter, proposal: dict[str, dict[str, str]],
                  existing: dict[str, dict[str, str]] | None,
                  global_slots: int, global_wall: int) -> dict[str, dict[str, str]]:
    heading("Per-user limits")
    users: dict[str, dict[str, str]] = {}

    root_proposal = (existing or proposal)["root"]
    default_slots = int(root_proposal.get("slots", proposal["root"]["slots"]))
    default_wall = int(root_proposal.get("max_wall_time", global_wall))
    slots = prompter.ask_int(
        "slots for [user:root]  (also the default for unlisted users)",
        default_slots, 1, global_slots)
    wall = prompter.ask_int("max_wall_time for [user:root] (seconds)",
                            default_wall, 1, global_wall)
    users["root"] = {"slots": str(slots), "max_wall_time": str(wall)}
    # The work-tree unlock credential is not proposed and never inherited;
    # preserve an operator-provided value untouched.
    if "credential" in root_proposal:
        users["root"]["credential"] = root_proposal["credential"]
    # Per-user GPU memory quota is likewise preserved verbatim (quotes and all).
    if "gpu_memory" in root_proposal:
        users["root"]["gpu_memory"] = root_proposal["gpu_memory"]

    if existing:
        extra = [n for n in existing if n != "root"]
    else:
        extra = [n for n in proposal if n != "root"]
    for name in extra:
        current = (existing or {}).get(name, {})
        u_slots = prompter.ask_int(
            f"slots for [user:{name}]  (blank/'0' keeps the inherited default)",
            int(current.get("slots", slots)), 1, global_slots)
        users[name] = {"slots": str(u_slots)}
        if "max_wall_time" in current:
            users[name]["max_wall_time"] = current["max_wall_time"]
        if "credential" in current:
            users[name]["credential"] = current["credential"]
        if "gpu_memory" in current:
            users[name]["gpu_memory"] = current["gpu_memory"]

    if prompter.interactive and prompter.ask_yes_no(
            "Add another user section?", False):
        while True:
            name = prompter.ask("username (blank to stop)", "")
            if not name:
                break
            u_slots = prompter.ask_int(f"slots for [user:{name}]", slots, 1,
                                       global_slots)
            users[name] = {"slots": str(u_slots)}
            if not prompter.ask_yes_no("Add another user section?", False):
                break
    return users


# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------


def run_make(jobs: int | None, dry_run: bool, clean: bool = True,
             force_clean: bool = False,
             prompter: "Prompter | None" = None) -> int:
    heading("Build")

    # Default: wipe stale objects/binaries before building. `make clean` also
    # runs `killall local-taskerhub`, so never silently kill a live server.
    if clean:
        pids = running_server()
        do_clean = True
        if pids and not force_clean:
            if prompter is not None and prompter.interactive:
                do_clean = prompter.ask_yes_no(
                    f"a hub is running (pid {', '.join(pids)}); make clean "
                    f"kills it. Clean anyway?", False)
            else:
                warn(f"a hub is running (pid {', '.join(pids)}); skipping "
                     f"`make clean` so it is not killed (use --force-clean)")
                do_clean = False
        if do_clean:
            cmd = ["make", "clean"]
            print(f"  $ {' '.join(cmd)}")
            if not dry_run:
                try:
                    proc = subprocess.run(cmd, cwd=str(REPO))
                except OSError as exc:
                    bad(f"cannot run make clean: {exc}")
                    return 1
                if proc.returncode != 0:
                    bad(f"make clean exited with status {proc.returncode}")
                    return proc.returncode
            print()

    cmd = ["make"]
    if jobs and jobs > 1:
        cmd.append(f"-j{jobs}")
    print(f"  $ {' '.join(cmd)}")
    if dry_run:
        info("dry run: not building")
        return 0
    try:
        proc = subprocess.run(cmd, cwd=str(REPO))
    except OSError as exc:
        bad(f"cannot run make: {exc}")
        return 1
    print()
    if proc.returncode == 0:
        ok("build finished")
    else:
        bad(f"make exited with status {proc.returncode}")
    return proc.returncode


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Detect the environment, confirm a build configuration, "
                    "write build-config.mk and config.ini, then run make.",
        epilog="After the first run, plain `make` is enough; it never re-runs "
               "this script. Command-line variables still override the "
               "confirmed defaults.",
    )
    parser.add_argument("-y", "--yes", action="store_true",
                        help="accept every proposal (non-interactive)")
    parser.add_argument("--mode", choices=MODE_ORDER,
                        help="set the build mode without prompting")
    parser.add_argument("--topology", choices=TOPOLOGY_ORDER,
                        help="topology.h grouping strategy for a CPU-binding "
                             "build (default: probe, then keep the previous "
                             "choice)")
    parser.add_argument("--ht", dest="topology_ht", action="store_true",
                        default=None,
                        help="include SMT siblings in each topology group")
    parser.add_argument("--no-ht", dest="topology_ht", action="store_false",
                        help="one PU per physical core (default)")
    pid_group = parser.add_mutually_exclusive_group()
    pid_group.add_argument("--pid-clean", dest="pid_cleaner",
                           action="store_true", default=None,
                           help="compile in and enable the MPI PID Cleaner "
                                "(default: off)")
    pid_group.add_argument("--no-pid-clean", dest="pid_cleaner",
                           action="store_false",
                           help="compile out the MPI PID Cleaner")
    parser.set_defaults(pid_cleaner=None)
    gpu_group = parser.add_mutually_exclusive_group()
    gpu_group.add_argument("--gpu", dest="gpu", action="store_true", default=None,
                           help="force GPU support on (default: auto-detect "
                                "NVIDIA GPUs)")
    gpu_group.add_argument("--no-gpu", dest="gpu", action="store_false",
                           help="build the CPU-only variant even if a GPU is "
                                "detected")
    parser.set_defaults(gpu=None)
    parser.add_argument("--config", type=Path, default=CONFIG_INI,
                        help="config.ini to read/write (default: ./config.ini)")
    parser.add_argument("--build-config", type=Path, default=BUILD_CONFIG,
                        help="generated defaults file (default: ./build-config.mk)")
    parser.add_argument("--dry-run", action="store_true",
                        help="report and show proposed changes, write nothing")
    parser.add_argument("--no-make", action="store_true",
                        help="configure only, do not build")
    parser.add_argument("--no-clean", action="store_true",
                        help="do not run `make clean` before building")
    parser.add_argument("--force-clean", action="store_true",
                        help="run `make clean` even if a hub is running "
                             "(it will be killed)")
    parser.add_argument("-j", "--jobs", type=int, default=None,
                        help="pass -jN to make")
    parser.add_argument("--force-config", action="store_true",
                        help="rewrite config.ini even if it already looks valid")
    return parser.parse_args()


def main() -> int:
    args = parse_args()

    heading("LocalTasker setup")
    print(f"  {style('repository:', DIM)} {REPO}")

    # ---- detect ---------------------------------------------------------
    cpu = detect_cpu_hwloc() or detect_cpu_sysfs()
    if not cpu.logical:
        bad("cannot determine the CPU topology (no /sys/devices/system/cpu)")
        return 1
    cg = detect_cgroups()
    tc = detect_toolchain()
    gpu = detect_gpu()

    if not tc.gnu11_ok:
        bad(f"no usable C compiler ({tc.cc}: {tc.gnu11_msg})")
        info("install gcc/clang and re-run ./make.py")
        return 1
    if not tc.sqlite_ok:
        bad("SQLite development files are missing or unlinkable "
            f"(headers: {'found' if tc.sqlite_header else 'missing'}, "
            f"sqlite3 cli: {'found' if tc.sqlite_cli else 'missing'})")
        info(f"detail: {tc.sqlite_msg}")
        info("install the SQLite development package, likely command(s):")
        for hint in sqlite_install_hints():
            info(f"  {hint}")
        return 1
    if not tc.sqlite_cli:
        warn("sqlite3 command-line tool not found (optional for the build)")
        info("likely install command(s) for this Linux host:")
        for hint in sqlite_install_hints():
            info(f"  {hint}")

    # ---- existing configuration ----------------------------------------
    cfg = None
    cfg_error = None
    if args.config.is_file():
        try:
            cfg = parse_config(args.config)
        except ConfigProblem as exc:
            cfg_error = str(exc)
    else:
        cfg_error = f"{args.config.name} not found"

    # ---- topology probe --------------------------------------------------
    # Runs before any prompt: a broken generator must be an environment
    # problem reported up front, not a build failure after the user confirmed
    # a binding mode. Cheap (one lstopo run) and skipped on non-/usr/bin python.
    previous = read_build_config(args.build_config)
    previous_topology = previous
    want_ht = (args.topology_ht if args.topology_ht is not None
               else previous_topology.get("ht") == "1")
    topo = probe_topology(include_ht=False)
    topo_ht = probe_topology(include_ht=True) if (want_ht and cpu.smt) else None

    # ---- propose --------------------------------------------------------
    # GPU support is orthogonal to the build mode: propose it when an NVIDIA
    # GPU is detected (default yes), then ask; --gpu/--no-gpu skip the question.
    gpu_enabled = bool(args.gpu is True or (args.gpu is None and gpu.available))
    proposal, notes = propose_mode(cpu, cg, tc, topo, gpu=gpu,
                                   gpu_choice=args.gpu)
    if args.mode:
        state = describe_mode(args.mode, cpu, cg, tc, topo)
        if not state.runnable:
            bad(f"mode '{args.mode}' cannot run here: {state.reason}")
            return 1
        proposal = args.mode

    print_report(cpu, cg, tc, cfg, cfg_error, proposal, notes, topo,
                 gpu=gpu, gpu_enabled=gpu_enabled)
    if args.gpu is True and not gpu.available:
        warn(f"--gpu forced on, but no NVIDIA GPU detected: {gpu.reason}")

    prompter = Prompter(assume_yes=args.yes)

    # ---- confirm --------------------------------------------------------
    mode = confirm_build_mode(prompter, proposal, cpu, cg, tc, topo)
    gpu_enabled = confirm_gpu(prompter, gpu,
                              default=bool(gpu is not None and gpu.available),
                              cli_choice=args.gpu)
    pid_cleaner = confirm_pid_cleaner(prompter, False, args.pid_cleaner)

    topology: tuple[str, bool] | None = None
    topology_cpus: int | None = None
    if MODES[mode]["cpu_bind"]:
        topology = confirm_topology(prompter, topo, topo_ht, cpu,
                                    previous_topology,
                                    args.topology, args.topology_ht)
        topology_cpus = topology_choice_cpus(topo, topo_ht, *topology)
    elif args.topology:
        info(f"--topology {args.topology} ignored: {mode} does not bind CPUs")

    existing_global = None
    existing_users = None
    if cfg is not None:
        existing_global = cfg.global_
        existing_users = {name: dict(values) for name, values in cfg.users.items()}

    defaults = propose_global_config(cpu, mode, topology_cpus)
    if existing_global:
        defaults = {k: existing_global.get(k, defaults[k]) for k in GLOBAL_KEYS}
    glob = confirm_global_config(prompter, defaults, existing_global)

    g_slots = int(glob["LT_SLOTS"])
    g_wall = int(glob["LT_MAX_WALL_TIME"])
    user_defaults = propose_users(cpu, mode, topology_cpus)
    users = confirm_users(prompter, user_defaults, existing_users, g_slots, g_wall)

    # ---- write ----------------------------------------------------------
    heading("Writing")
    wrote_build = write_build_config(mode, cpu, cg, tc, args.build_config,
                                     args.dry_run, topology,
                                     pid_cleaner=pid_cleaner,
                                     gpu=gpu, gpu_enabled=gpu_enabled)
    if wrote_build:
        ok(f"{args.build_config.name} updated ({mode}; "
           f"GPU {'on' if gpu_enabled else 'off'}; "
           f"PID cleaner {'on' if pid_cleaner else 'off'})")

    if args.config.is_file():
        old_text = args.config.read_text()
        new_ini = patch_config_ini(old_text, glob, users, gpu=gpu,
                                   gpu_enabled=gpu_enabled,
                                   pid_cleaner=pid_cleaner)
        if old_text != new_ini:
            wrote = write_config_ini(args.config, new_ini, args.dry_run)
            if wrote:
                ok(f"{args.config.name} updated (comments preserved)")
        else:
            info(f"{args.config.name} already up to date")
    else:
        new_ini = render_config_ini(glob, users, cpu, gpu=gpu,
                                    gpu_enabled=gpu_enabled,
                                    pid_cleaner=pid_cleaner)
        wrote = write_config_ini(args.config, new_ini, args.dry_run)
        if wrote:
            ok(f"{args.config.name} created")

    if topology is not None:
        if not generate_topology(mode, topology[0], topology[1], args.dry_run):
            return 1

    if args.dry_run:
        heading("Summary")
        info(f"mode {mode}; GPU {'enabled' if gpu_enabled else 'disabled'}; "
             f"PID cleaner {'enabled' if pid_cleaner else 'disabled'}; dry run, "
             "so nothing was written or built")
        return 0

    if args.no_make:
        heading("Next")
        info(f"run `make` to build with the confirmed defaults "
             f"(GPU {'on' if gpu_enabled else 'off'})")
        return 0

    return run_make(args.jobs, args.dry_run, clean=not args.no_clean,
                    force_clean=args.force_clean, prompter=prompter)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        print()
        print("  cancelled; nothing further was written")
        raise SystemExit(130)
