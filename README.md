# LocalTasker

A **multi-user job scheduler** — a lightweight Slurm for a shared workstation. Two binaries: `local-tasker` (client CLI) and `local-taskerhub` (root daemon). No cluster to deploy, no database to set up, no daemon framework.

LocalTasker comes from the Task Spooler family of job spoolers, but it is no longer "a spooler with a different name". It has been extended into a different kind of tool: a central multi-user queue with crash recovery, cgroups resource control, NUMA-aware CPU binding, wall-time scheduling and a much larger CLI. The name reflects what the project became after that development, not a simple rebrand.

[中文文档](README_CN.md) · [Upstream Task Spooler](https://github.com/justanhduc/task-spooler) · [Changelog](CHANGELOG.md)

## What LocalTasker does today

- **Multi-user central queue** — one root daemon serves everyone; per-user slot budgets, `SO_PEERCRED` authentication, live config reload (`local-tasker -X`).
- **Crash-safe** — SQLite3 in WAL mode keeps jobs, states and timings across crashes and reboots; clients auto-reconnect and re-attach running jobs after a server restart.
- **Resource control** — cgroups v1/v2 CPU quotas and freezer-based pause/resume; optional NUMA-aware CPU binding with cpuset and automatic defragmentation.
- **Scheduling** — dependencies (`-D` / `-W`), wall-time limits with auto-pause and requeue (`--wtime`, `--add-wtime`), delayed start (`--at`), labels and priorities.
- **Visibility** — `-l` / `-A`, `-i`, `-s`, `-M json|tab|default`, `-t`, `-c`, `-o`, `--find-by-pid`.
- **Waiting with state notifications** — `--wait-time` submits or attaches to a job, pushes state changes over the Unix socket (no polling), and returns the same detailed info as `-i` on completion or timeout; a timeout never cancels or kills the job.
- **Resource monitoring** — `-i` reports whole-job CPU user/system/total, CPU efficiency (may exceed 100% for MPI), sampled RSS average/peak/current, and main-PID VIRT. CPU comes from the job cgroup, so it covers every rank/child/thread; RSS is polled at a configurable low frequency.
- **GPU scheduling & isolation** — dedicated GPU build (`GPU=1`, auto-detected by `./make.py`), `-g/--gpu` multi-GPU memory requests, per-user GPU memory quotas, shared LocalTasker MPS, asynchronous memory monitoring with `increase`/`kill` overuse policies, `--gpu-detail` display, and cgroup device isolation (CPU jobs cannot touch GPUs; GPU jobs only reach their assigned cards). See [`docs/gpu.md`](docs/gpu.md).
- **Automation** — `--on-finish` hooks with placeholders, `--n-retry`, stuck-job health checks, server-side environment flags.
- **Simple operations** — all server settings in `config.ini`, host detection via `./make.py`, `--daemon` / `--start-service` / `--only-daemon`, single-instance guard.

## New compared with the original Task Spooler

The upstream project lives at [justanhduc/task-spooler](https://github.com/justanhduc/task-spooler). It queues CPU/GPU jobs for one user and offers GPU auto-allocation, parallel-job limits, labels, dependencies and foreground/background execution. LocalTasker keeps the familiar command shape, but the following capabilities and options were added here and **do not exist upstream**:

| Capability | LocalTasker option | What it adds |
|---|---|---|
| Central multi-user scheduler | `-A`, `-X`, `--suspend`, `--resume`, `[user:NAME]` in `config.ini` | One root-managed queue, authenticated peers, per-user slot limits |
| Crash recovery | SQLite3 WAL + automatic client reconnect | Jobs, states and timings survive restarts; running jobs re-attach seamlessly |
| cgroups resource isolation | `--pause`, `--cont`, `make CGROUP_V2=1` | Real CPU quotas and freezer-based freeze/thaw (upstream has none) |
| Wall-time management | `--wtime`, `--add-wtime`, `--requeue` | Timed-out jobs are paused, moved to the queue tail and given a cooldown |
| Scheduled execution | `--at` | Start at `+5m`, `14:00` or an ISO-style timestamp |
| CPU / NUMA binding | `LT_CPU_BIND=1`, `--no-bind`, `--no-bind-defrag` | Topology-aware allocation, cpuset, NUMA-preserving defrag |
| GPU scheduling & quotas | `GPU=1`, `-g/--gpu`, `--gpu-detail` | Multi-GPU memory requests, per-user quotas, shared MPS, async monitor, cgroup device isolation (see `docs/gpu.md`) |
| PID lookup | `--find-by-pid` | Find which job owns a PID, including its descendants |
| Rich job callbacks | `--on-finish`, `LT_ONFINISH` | Placeholders for exit code, timings, label, slots, output path |
| Job health check | automatic | Stuck RUNNING jobs become `ABNORMAL` and release their slots |
| Stderr separation | `-e` | Writes `<output>.err` (upstream's `-E` writes a `.e` file) |
| Server configuration file | `config.ini` | Deterministic, validated settings instead of `TS_*` environment variables |
| Host-aware setup | `./make.py` | Detects topology, cgroups version and toolchain before building |
| Non-root test channel | `make DEBUG=1` | Separate socket, database and binaries; cgroups compiled out |
| Retries | `--n-retry` | Re-run a job that fails within 15 seconds |
| Server lock | `--lock-lt`, `--unlock-lt` | Lock the queue for maintenance |
| Service management | `--start-service`, `--only-daemon` | Client-side auto-launch and single-instance enforcement |
| Strict slot requests | `-N` (minimum 1) | The client rejects `-N 0` before contacting the server |
| Bounded waiting with live state | `--wait-time` | Submit or attach to a job, wait up to a timeout with socket state notifications, and print full `-i` info; timeout leaves the job running |

Inherited from Task Spooler and still present: `-l`, `-t`, `-c`, `-p`, `-o`, `-i`, `-s`, `-r`, `-w`, `-k`, `-T`, `-u`, `-U`, `-S`, `-C`, `-K`, `-D`, `-W`, `-L`, `-N`, `-d`, `-B`, `-n`, `-z`, `-O`, `-f`, `-M`, `-a`, `-F`, `-R`, `-q`. Upstream's GPU flags (`-G`, `TS_VISIBLE_DEVICES`) and e-mail notification (`-m`, `TS_MAILTO`) are not part of LocalTasker; `-g/--gpu` here is the new LocalTasker multi-GPU memory request interface documented in `docs/gpu.md`.

## Quick start

```bash
./make.py                          # first run: detect the host, confirm, build
sudo ./local-taskerhub --daemon    # start the server (root only)
./local-tasker -l                  # list jobs
./local-tasker sleep 30            # enqueue a job
./local-tasker -r <id>             # remove a job
./local-tasker -k <id>             # kill a running job
./local-tasker --wait-time 300 sleep 30   # submit and wait up to 300s (recommended)
./local-tasker -J <id> --wait-time 300    # wait for an existing job up to 300s
```

**If you need to wait for a job, prefer `--wait-time` over `-w` or polling.**
It keeps a bounded wait, receives state changes as server notifications, and
prints the full task state on finish or timeout.

When nothing is listening and the client runs as root, `local-tasker` launches `local-taskerhub` on demand.

### Waiting for jobs with `--wait-time`

```bash
./local-tasker --wait-time 300 ./run.sh        # option before the command
./local-tasker ./run.sh --wait-time 300        # ... or after the command
./local-tasker -J 1001 --wait-time 300         # wait for an existing job
```

- The command returns the same detailed output as `-i <id>` when the job
  finishes, fails, is killed, or when the timeout expires.
- On timeout the current state is always returned (queued, running, paused,
  finished, ...), with details appropriate to that state. The job itself is
  never cancelled or killed by a timeout.
- An already-finished job returns immediately. A job that no longer exists
  reports an error with a non-zero exit status.
- State changes are delivered by the server over the Unix socket; clients do
  not poll. Multiple clients can wait for the same job with independent
  connections and timeouts, and one client disconnecting does not affect the
  others.
- The time argument is either a plain number of seconds (`300`) or a number
  with a unit suffix: `s`, `m`, `h`, `d`, `w`; decimals and combinations such
  as `0.5m` or `1m30s` are accepted.
- `--wait-time` works with the debug channel (`make DEBUG=1`) for testing
  without root.

### On-finish callback example

```bash
./local-tasker --on-finish "cat > job-{jobid}.info << 'EOF'
 pid={pid}  label={label}  exitcode={exitcode}
 realtime={realtime} usertime={usertime} systime={systime} pausetime={pausetime}
 start_time={start_time} enque_time={enque_time} end_time={end_time}
 slots={slots}
EOF" -L test_job sleep 10
```

Once the job ends, `job-<id>.info` holds the resolved values — handy for logging, notifications or chaining workflows.

## Build

### First build: `./make.py`

`./make.py` requires **Python 3** (a Python 2.7 invocation is rejected with a clear error). It checks CPU/NUMA topology (hwloc or sysfs), the cgroups version actually available in the kernel, and the toolchain. It proposes a build mode and server configuration, asks you to confirm or adjust each value (Enter accepts), writes `config.ini` and `build-config.mk`, then runs `make clean` followed by `make` (use `--no-clean` to skip the clean). A mode the host cannot run is reported as unavailable with the reason.

`topology.h` is the one artefact a CPU-binding build cannot compile without, and it is generated from live host detection rather than shipped. So the generator is probed **before** the first question: if `gen_topology.py` cannot produce a header on this host (no hwloc/`lstopo`, unreadable topology), the binding modes are marked unavailable with that reason instead of failing after you have already confirmed everything. When you do pick a binding mode, `make.py` asks how cores should be grouped — `by_l2`, `by_core`, `by_l1`, `by_l3` or `by_numa`, showing the group and CPU count each gives — and remembers the answer in `build-config.mk`, so a re-run keeps the same CPU layout. `LT_SLOTS` is proposed from that topology's real CPU count.

`make.py` also asks whether to compile in the optional **MPI PID Cleaner**. The default answer is **no**; use `--pid-clean` or `--no-pid-clean` to choose non-interactively. The choice is recorded as `LT_DEFAULT_PID_CLEANER` in `build-config.mk`.

It never rewrites the Makefile; `build-config.mk` only supplies defaults and command-line variables always win. Re-running it updates values in place, keeps your comments and backs up the old `config.ini` to `config.ini.bak`.

`config.ini` names real system users and is gitignored; `config.ini.example` is the tracked template:

```bash
cp config.ini.example config.ini    # or let ./make.py write one
```

### Build outputs

`make` produces exactly two binaries in the repository root:

| Binary | Role |
|---|---|
| `local-tasker` | client CLI — the command you type |
| `local-taskerhub` | server daemon — runs as root |

There is no configure step and no autotools.

### Build modes

```bash
make                            # use the defaults confirmed by ./make.py
make DEBUG=1                    # non-root test channel (local-tasker-debug / local-taskerhub-debug)
make DEBUG=0                    # force a release build
make CGROUP_V2=1                # cgroups v2 backend
make CGROUP_V2=0                # force cgroups v1
make LT_CPU_BIND=1              # CPU binding (needs hwloc-generated topology.h)
make PID_CLEANER=1              # also compile in the MPI PID Cleaner
make GPU=1                      # enable GPU support (auto-detected by ./make.py)
make GPU=0                      # force the CPU-only build
make CGROUP_V2=1 LT_CPU_BIND=1 GPU=1  # combined
make clean                      # remove objects and all binaries
./tools/install_make            # install to /usr/local (root required)
```

The switches are booleans: `1/true/yes/on` enable, `0/false/no/off` disable. `./make.py` automatically detects an NVIDIA GPU via `nvidia-smi`; when one is found it asks whether to enable the GPU build (default yes) and records `LT_DEFAULT_GPU := 1`, falling back to the CPU-only build when absent or declined. `--gpu` / `--no-gpu` skip the question. Every variant links to the same binary names, so check what you built:

```bash
./local-tasker -V    # e.g. "Build: cgroups v2, cpu-bind off, gpu on, release"
```

`make install` installs both binaries to `$(PREFIX)/bin` plus `local-tasker.1` to `$(PREFIX)/share/man/man1`. A systemd unit, `local-tasker.service`, runs `local-taskerhub --daemon`.

The `DEBUG=1` channel is for automated tests only: its own socket (`/tmp/socket-lt.debug`), its own database under `/tmp/localtasker-debug/`, and cgroups compiled out. It is not a release build.

## Configuration

All **server** settings live in `config.ini`, read at startup from the directory holding `local-taskerhub` (override with `--config PATH`). Server settings never come from environment variables.

```ini
[global]
LT_SERVICE_NAME = intel_laptop   # required, non-empty; shown in list header
LT_SLOTS = 16                    # system-wide concurrent slots
LT_MAX_WALL_TIME = 604800        # per-job wall-time cap, seconds
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt   # per-job audit log FILE, one line per started job
LT_SQLITE_PATH = ./local-tasker.db
LT_MAXFINISHED = 1000            # finished jobs retained
LT_MAXCONN = 1000
LT_RSS_INTERVAL = 5              # RSS sample interval, seconds; 0 disables

[user:root]                      # required; root's own limits
slots = 10
max_wall_time = 604800

[user:john]                      # only listed users may connect
slots = 4                        # max_wall_time inherited from [user:root]
gpu_memory = "0=8G,1=12G"        # optional per-GPU memory quota (G/M, inherited from root)

[GPU.config]                     # optional GPU scheduling configuration
GPU_ID = "0,1"                   # omit to auto-detect all available NVIDIA GPUs
GPU_MEMORY_POLICY = increase     # overuse policy: increase | kill
GPU_MONITOR_INTERVAL = 20        # memory-monitor sampling interval (seconds, default 20)

[pidclean.mpi]                   # optional MPI PID Cleaner
select = "mpiexec|mpirun"        # pgrep regex on process name
timeout = 300                    # seconds before an unowned match is cleaned
group = students                 # only processes owned by this Linux group
path =                           # executable whitelist; empty disables cleaner
    /opt/intel2026/oneapi/mpi/2021.18/bin/mpiexec.hydra
    /opt/intel/oneapi/mpi/2021.6.0/bin/mpiexec.hydra
```

The optional `[pidclean.mpi]` section runs a background MPI PID Cleaner (every
60 s). It is **disabled by default** and must be opted into at build time —
`./make.py` asks whether to enable it (default no), or use `--pid-clean`, or
`make PID_CLEANER=1`; `make PID_CLEANER=0` compiles it out completely. It uses
`pgrep` for `select`, checks Linux group membership and the `/proc/PID/exe`
whitelist, then reads LocalTasker job cgroups (enumerating the
`LOCALTASKER_*` cgroup directories and their `cgroup.procs`) to see whether the
process (or a descendant) belongs to an active job. Unowned matches are tracked
for `timeout` seconds and then their entire process tree is terminated (children
first, `SIGTERM` then `SIGKILL`). The cache uses `/proc/PID/stat` starttime to
resist PID reuse. An empty `path` disables the thread even when compiled in.

> **Verified:** cgroups v2 and the MPI PID Cleaner are covered by
> `tools/cgroups-v2-selftest.sh` (unprivileged fake-v2-tree test) and
> `tools/cgroups-v2-root-selftest.sh` (real root run on a cgroups v2 host,
> covering PID ownership/cleanup together with CPU quotas, cpuset binding,
> PID acquisition, pause/resume and crash/restart recovery). Stop any
> production hub before running the root test. Debug builds disable the
> cleaner because they own no cgroups.

The GPU feature has its own root test: `sudo ./tools/gpu-root-selftest.sh`
(private GPU build, real CUDA probe `tools/gpu_probe.c`, cgroup device
isolation, multi-GPU requests, pause/quota retention, SQLite crash recovery,
and overuse policy when the driver reports numeric process memory). See
`docs/gpu.md` for configuration, scheduling rules, cgroups v2/v1 isolation
and WSL limitations.

Rules, all enforced at startup:

- `[global]` and `[user:root]` are required, and every required `[global]` key must be present. `LT_RSS_INTERVAL` is optional (default 5 s; 0 disables RSS sampling).
- A user value above the matching global cap is clamped (and reported).
- Missing keys in `[user:NAME]` are inherited from `[user:root]`; a user with no section is rejected at connect time (only users listed in `config.ini` are admitted).
- Unknown sections/keys, malformed lines and non-positive numbers are fatal — the server refuses to start rather than guessing.
- Relative paths resolve against the config file's directory.
- Usernames are resolved to UIDs via `getpwnam()`, so no UIDs appear in the file.

The effective configuration is printed at startup, so runs are reproducible and assertable. `local-tasker -X` (root only) re-reads `config.ini` at runtime: user sections may be reordered, added or edited, but no configured user may be removed, and global settings stay at their startup values. `local-taskerhub -X` / `--refresh-config` does the same directly; `local-taskerhub -k` / `--shutdown` asks the running server to exit; `local-taskerhub --reset-slots N` (root only, `N >= 0`) resets the service-wide slot limit at runtime. If running jobs then occupy more than N slots, as few jobs as possible are requeued (shorter runtime first, then larger slot usage; a single job that covers the excess is preferred). All hub actions are root-only and never start a new daemon when none is running.

Client-side environment variables still exist:

| Variable | Default | Purpose |
|---|---|---|
| `LT_SOCKET` | `$TMPDIR/socket-lt.root` | Unix socket path |
| `LT_SERVER_BIN` | *(unset)* | Path to `local-taskerhub` for on-demand launch |
| `LT_SAVELIST` | *(unset)* | Crash-recovery dump of the job list |
| `LT_ONFINISH` | *(unset)* | Default on-finish command |
| `LT_ENV` | *(unset)* | Command that gathers job info at enqueue |
| `TMPDIR` | `/tmp` | Fallback directory for output files |

For users migrating from older "Task Spooler PLUS 2.x" builds, `docs/origin-and-usage.md` documents the environment-variable map, database and socket changes, cgroup prefixes and the protocol pairing (client and server must be replaced together; protocol version 737).

## How it works

```
local-tasker (client)  ──Unix socket──▶  local-taskerhub (server daemon, root)
   │                                        │
   fork() + exec(cmd)                       │  manages queue, slots, users
   │                                        │  persists to SQLite3 (WAL)
   waitpid() → reports result               │  never runs user commands
```

The daemon authenticates callers with `SO_PEERCRED` and runs a single-threaded `select()` loop. The client forks and executes each job, so jobs keep the user's environment, ulimits and working directory. After a crash the client reconnects with `RECONNECT` and reports the result with `ENDJOB`; after a reboot the queue is restored from SQLite.

### Cgroups and CPU binding

- `make` — cgroups v1 (`cpu.cfs_quota_us` + `freezer.state`)
- `make CGROUP_V2=1` — cgroups v2 (`cpu.max` + `cgroup.freeze`)

Both provide CPU quotas and freezer-based pause/resume. Check your host with `mount | grep cgroup`.

With `LT_CPU_BIND=1`, the topology is detected automatically and jobs are bound to the best CPU group. Hyper-Threading siblings are excluded by default; pass `--ht` to the topology generator to include them. Allocations are defragmented after jobs finish, preserving NUMA affinity where possible. A live job's cpuset is only ever enlarged, never shrunk, so MPI workloads keep a consistent CPU view.

### Two binaries

`local-tasker` is the client CLI; `local-taskerhub` is the server daemon. The client locates the hub in this order:

1. `LT_SERVER_BIN`
2. `local-taskerhub` next to the client binary (`/proc/self/exe`)
3. `local-taskerhub` on `PATH`

`--daemon` / `--only-daemon` exec the server in place; `--start-service` launches it on demand. The daemon checks `/proc` at startup and refuses a second root instance.

### Common problems

- **Server stuck** — remove the socket (`/tmp/socket-lt.root`) and restart.
- **After SIGKILL** — `.db-wal` / `.db-shm` files remain; SQLite recovers on next open.
- **After a crash** — running jobs lose exit-code and signal information, but the job records survive.

## Command reference

See the bundled `local-tasker.1` man page or run `local-tasker -h`. Abbreviated help:

```
usage: ./local-tasker [action] [-nfd] [-L <lab>] [-D <id>] [cmd...]

Environment variables:
  LT_SOCKET        Unix socket path (default: $TMPDIR/socket-lt.root)
  LT_SERVER_BIN    Path to the local-taskerhub server binary (auto-launch)
  LT_ENV           Command to gather job info during enqueue
  LT_ONFINISH      Default on-finish command (overridden by --on-finish)
  LT_SAVELIST      Crash recovery file for job list
  TMPDIR           Temporary output files directory
  Server settings come from config.ini, not from the environment.

Long option actions:
  --getenv / --setenv / --unsetenv [var]   Manage server environment flags
  --get-label, -a [id]       Show job label
  --full-cmd, -F [id]        Show full command
  --check-daemon             Verify daemon status
  --count-running, -R        Count running jobs
  --last-queue-id, -q        Show last added job ID
  --serialize, -M [fmt]      Export list (default/json/tab); -M json -J <id> for one job
  --tmp                      Store logs in the temp directory
  --pause / --cont / --requeue [id]       Pause / resume / requeue a job
  --suspend / --resume [user] Suspend or resume a user's jobs
  --lock-lt / --unlock-lt    Lock / unlock the server
  --wtime [time]             Wall-time limit (30s, 3.4m, 1.5H, 2d)
  --find-by-pid [pid]        Find the job owning a PID (including children)
  --on-finish [tmpl]         Run a command after a job finishes
                             Placeholders: {jobid} {output} {exitcode} {pid}
                             {label} {command} {realtime} {slots} ...
  --at [time]                Schedule: +5m, 14:00, 2025-06-01T14:00
  --no-bind / --no-bind-defrag            Disable CPU binding / defrag
  --n-retry [N]              Max retries if a job fails within 15 sec
  --add-wtime [time]         Add/subtract wall time (root, negative OK)
  --jobid, -J [id]           Specify job ID
  --wait-time [time]         Wait up to this long for a submitted/-J job,
                             then show its -i details (recommended for waiting)
  --clear-finished-jobs      Clear finished jobs (asks a normal user before
                             clearing own work-tree tagged jobs; root clears all)
  --daemon / --start-service / --only-daemon   Server management (root)

Actions:
  -A    List all users' jobs      -X    Reload user config (root)
  -K    Stop server (root)        -C    Clear finished jobs
  Hub:  -k / --shutdown           stop the running server (root)
        -X / --refresh-config     reload user sections (root)
        --reset-slots N           reset service slots to N (root, N >= 0)
  -l    List jobs (default)       -S [n] Get/set max slots (root)
  -t/-c/-p/-o/-i/-s [id]          Tail / full output / PID / output path / info+resources / state
  -r/-w/-k [id]                   Remove / wait / SIGTERM
  -T    SIGTERM all jobs (root)   -u/-U Prioritize / swap jobs
  -h    Help                       -V    Version

Job options:
  -B    Exit if queue full        -n    Discard output
  -O [name] Set output filename   -z    Gzip output
  -e    Separate stderr into <output>.err
  -f    Run in foreground         -d    Run after last queued job
  -D [ids] / -W [ids]             Run after jobs finish / finish successfully
  -L [label] Assign a label       -N [n] Request slots (default 1, minimum 1)
```

## Credits and license

LocalTasker is licensed under **GNU GPL v2** (see `COPYING`). It is a derivative of Task Spooler, so the upstream copyright is retained:

```
LocalTasker - a multi-user job scheduler like slurm.
Copyright (C) 2007-2026 Kylin JIANG - Lluís Batlle i Rossell
```

**Lluís Batlle i Rossell** wrote the original Task Spooler; **Kylin JIANG** is the current primary author and maintainer of LocalTasker. Dup Nguyen contributed GPU support upstream, and the usual packagers (Andrew Pantyukhin, Alessandro Öhler, Alexander V. Inyukhin, Pascal Bleser, Gnomeye, Eric Keller) are acknowledged in the project history.
