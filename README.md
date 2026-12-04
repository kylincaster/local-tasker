# LocalTasker

A **multi-user job scheduler** — think of it as a lightweight Slurm for shared workstations. No cluster infrastructure, no external database to configure, no autotools. Just two small binaries: `localtasker` (client) and `localtaskerhub` (server daemon).

Originally a single-user task queue, LocalTasker has been transformed by **Kylin JIANG** into a multi-user job scheduler with crash recovery, cgroups resource isolation, and NUMA-aware CPU binding — bringing Slurm-like scheduling to small shared machines.

[中文文档](README_CN.md) · [Origin, rename and usage guide](docs/origin-and-usage.md)

## Why LocalTasker?

### vs. the original Task Spooler

| | Original TS | LocalTasker |
|---|---|---|
| **Users** | One queue per user | Central server, multi-user with per-user slot limits |
| **Recovery** | Jobs lost on crash | SQLite3 WAL — all jobs, states, timings survive crashes and reboots |
| **Resource control** | None | cgroups v1/v2 CPU limiting, freezer pause/resume, NUMA CPU binding |
| **Scheduling** | FIFO only | Dependency chains, wall-time auto-pause, `--at` scheduled execution |
| **User management** | None | Dynamic user config, suspend/resume per user, `localtasker -X` hot-reload |
| **Client resilience** | Disconnected on server restart | Auto-reconnect, re-attach running jobs seamlessly |

### vs. Slurm

| | Slurm | LocalTasker |
|---|---|---|
| **Setup** | `slurmctld`, `slurmd`, `munge`, MySQL, config files | Two binaries, one config file |
| **Target** | Clusters (hundreds–thousands of nodes) | Workstations (1 node, several–tens of users) |
| **Multi-user** | ✓ | ✓ |
| **Job recovery** | Via database | SQLite3 WAL |
| **CPU/NUMA binding** | `--cpu-bind` / `--mem-bind` | `LT_CPU_BIND=1`, NUMA-aware allocator |
| **cgroups** | v1/v2 (via plugin) | v1/v2 (built-in) |
| **Wall-time limits** | ✓ | ✓ (auto-pause + re-queue) |
| **Per-job callbacks** | Epilog/Prolog scripts | `--on-finish` hook with placeholders |

If you have a shared workstation with a handful of users running simulation or ML workloads, LocalTasker gives you Slurm-like job management without the operational burden.

## How it Started

LocalTasker began as a fork of [Task Spooler by Lluís Batlle i Rossell](https://vicerveza.homeunix.net/~viric/soft/ts/). **Kylin JIANG** transformed it from a single-user queue into a multi-user system with:

- **cgroups v1/v2** — CPU quota limiting, freezer-based pause/resume, cpuset NUMA binding
- **SQLite3 crash recovery** — jobs, states, and timing data survive reboots
- **CPU/NUMA binding allocator** — topology-aware, best-fit group selection, auto-defrag with NUMA affinity preservation
- **Dynamic user management** — `struct User` via `vec_t`, config hot-reload, per-user suspend/resume
- **Wall-time enforcement** — auto-pause timed-out jobs, re-queue with extended deadline
- **Client auto-reconnect** — running jobs survive server restarts

### Why the name changed

The rename is anchored on commit `8cb6f20` ("feat: split into client/server binaries and rebrand to LocalTasker"). The trigger was architectural: the single `ts` binary was split into two independently linked binaries — `localtasker` (client CLI) and `localtaskerhub` (server daemon) — so a name describing one binary no longer fits. Three reasons made the rename the right call:

1. **Semantics changed:** Task Spooler is "a task spooler for one user"; LocalTasker is "a job scheduler for one machine shared by several users" — a central queue, per-user slot limits, crash recovery, cgroups resource control. Keeping the `ts` name would make users expect single-user Task Spooler behaviour.
2. **Real name-collision risk:** `ts` is mature and widely packaged, so on a shared host the genuine upstream `ts` may already be installed — same binary name, same `TS_*` environment variables, same `socket-ts` path, same `ts_out.*` files. The two would step on each other constantly.
3. **The client/server split should be visible in the names:** one binary is what you type, the other runs as root.

The rebrand renamed the whole shared surface consistently:

| Old (Task Spooler / PLUS) | New (LocalTasker) |
|---|---|
| `ts` / `tsd` binaries | `localtasker` / `localtaskerhub` |
| `TS_*` environment variables | `LT_*` (server settings later moved to `config.ini`) |
| `TASK_SPOOLER_*` cgroup prefix | `LOCALTASKER_*` |
| `socket-ts` | `socket-lt` |
| `ts_out.*` output files | `lt_out.*` |
| `--lock-ts` / `--unlock-ts` | `--lock-lt` / `--unlock-lt` |
| `ts.1` man page | `localtasker.1` |
| `task-spooler.service` systemd unit | `localtasker.service` |
| `ts-guardian.*` tools | `lt-guardian.*` |

Because every shared namespace is now disjoint, LocalTasker and upstream Task Spooler can be installed and run side by side on the same machine.

### Changelog

See [CHANGELOG](CHANGELOG.md).

## Features

- **Cross-platform** task queue for GNU/Linux, Darwin, Cygwin, FreeBSD
- **Multi-user support** with per-user slot limits
- **Fatal crash recovery** via SQLite3 (WAL mode) — jobs, states, and timings survive reboots
- **Cgroups CPU limiting** and **freezer-based pause/resume** (v1 and v2, compile-time selectable)
- **Wall-time management** — auto-pause and re-queue timed-out tasks; `--add-wtime` accepts negative values to reduce time
- **Job health check** — automatically detects stuck RUNNING jobs (empty output + no child processes), transitions to `ABNORMAL` state and frees slots; runs every 10s
- **Global user control** — suspend/resume all jobs for a single user
- **Comprehensive output** in default, JSON, and tab-separated formats
- **Simple build** — just `make` (no autotools)
- **PID lookup** (`--find-by-pid`) to identify which job owns a process (including descendants)
- **Scheduled execution** (`--at`) — delay jobs until a specified time (+5m, 14:00, 2025-06-01T14:00)
- **CPU binding** (`LT_CPU_BIND`) — NUMA-aware topology-based CPU allocation with cgroups cpuset v1/v2, HT exclusion, and crash-restart recovery
- **Crash survival** — jobs persist through server restart with automatic client reconnect
- **Post-job hook** (`--on-finish`) — run a command after a job finishes, with access to job info via placeholders

## Tools

- `tools/migrate_uid.py` — Migrate old `uid` column (vec index) to Linux UIDs in `localtasker.db`
- `tools/clear_finished.py` — Clear or `--drop` + recreate the Finished table
- `tools/gen_topology.py` — Generate the CPU topology headers in one go, skipping trivial/duplicate strategies

## Quick Start

```bash
./make.py                       # detect the host, confirm a build mode, build
sudo ./localtaskerhub --daemon  # start the server as daemon (root only)
./localtasker -l                # list jobs
./localtasker sleep 30          # enqueue a job
./localtasker -r <id>           # remove a job
./localtasker -k <id>           # kill a running job
./localtasker -w <id>           # wait for a job to finish
```

When no server is running, the `localtasker` client starts `localtaskerhub` automatically if it is executed as root (see [Two binaries](#two-binaries)).

### Per-job callback example

`--on-finish` lets you run a command after a job finishes, with full job info via placeholders:

```bash
./localtasker --on-finish "cat > job-{jobid}.info << 'EOF'
 pid={pid}  label={label}  exitcode={exitcode}
 realtime={realtime} usertime={usertime} systime={systime} pausetime={pausetime}
 start_time={start_time}
 enque_time={enque_time}
 end_time={end_time}
 slots={slots}
EOF" -L test_job sleep 10
```

After the job finishes, `job-<id>.info` will contain all the resolved values — useful for logging, email notifications (`--on-finish "sendmail {exitcode} ..."`), or chaining workflows.

## Build & Install

```bash
./make.py                 # one-time: detect, confirm, write config, build
make                      # afterwards: rebuild with the confirmed defaults
make clean                # Remove objects and both binaries
./install_make            # Install to /usr/local (needs root)
```

### First-time setup: `make.py`

`./make.py` inspects the machine and proposes a build that can actually run on
it, then writes the configuration that `make` consumes:

```
scan the host  ->  CPU topology, cgroups v1/v2, toolchain, config.ini
              ->  report + proposal (recommended mode marked)
              ->  you confirm or adjust every value (Enter accepts)
              ->  write config.ini and build-config.mk
              ->  run make
```

It checks CPU/NUMA topology (hwloc when installed, sysfs otherwise), whether the
kernel really provides cgroups v1 or v2, and that the compiler, `sqlite3`
headers and `make` are usable. A mode the host cannot run is reported as
unavailable with the reason instead of being offered.

What it writes:

| File | Purpose |
|------|---------|
| `config.ini` | Server runtime settings (`[global]` + `[user:NAME]`), validated before writing |
| `build-config.mk` | The confirmed build mode, read by the Makefile as its default |
| `topology.h` | Only for CPU-binding builds, via `gen_topology_reviewed.py` |

**The Makefile is never rewritten** — `build-config.mk` only supplies defaults,
so hand edits to the Makefile survive, and the build never re-runs detection.
Re-running `./make.py` updates values in place, keeps your comments and layout,
and backs up the previous `config.ini` to `config.ini.bak`.

`config.ini` is machine-local (it names real system users), so it is gitignored;
the checked-in template is `config.ini.example`. Copy it, or let `./make.py`
write one:

```bash
cp config.ini.example config.ini    # or:
./make.py                           # proposes values for this host
```

### Manual build modes

The original switches still work and always override the generated defaults:

```bash
make                            # whatever ./make.py confirmed
make DEBUG=1                    # non-root test channel (localtasker-debug)
make DEBUG=0                    # force a release build
make CGROUP_V2=1                # cgroups v2 backend
make CGROUP_V2=0                # force cgroups v1
make LT_CPU_BIND=1              # CPU binding (needs topology.h from hwloc)
make CGROUP_V2=1 LT_CPU_BIND=1  # combined
```

The three switches are booleans: `1/true/yes/on` enable, `0/false/no/off` disable.
Every variant reports itself in `localtasker -V`, the hub banner and the
diagnostic log, because all variants link to the same binary names.

`make install` installs both binaries to `$(PREFIX)/bin` plus `localtasker.1` to `$(PREFIX)/share/man/man1`. A systemd unit is provided as `localtasker.service` (it runs `localtaskerhub --daemon`).

### Configuration: `config.ini`

All server settings live in **`config.ini`**, read at startup from the directory
holding `localtaskerhub` (override with `--config PATH`). Environment variables
are **not** consulted for server configuration — one file, one behaviour.

```ini
[global]
LT_SLOTS = 16                    # system-wide concurrent slots
LT_MAX_WALL_TIME = 604800        # job wall-time cap, seconds
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./logs         # directory (or a file path)
LT_SQLITE_PATH = ./localtasker.db
LT_MAXFINISHED = 1000            # finished jobs retained
LT_MAXCONN = 128

[user:root]                      # required; also the default template
slots = 10
max_wall_time = 604800

[user:kylin]
slots = 10
max_wall_time = 324800

[user:test1]
slots = 10                       # max_wall_time inherited from [user:root]
```

Rules:

- `[global]` and `[user:root]` are required, and every `[global]` key must be present.
- A user value above the matching global cap is **clamped** to it (and reported).
- A key missing from `[user:NAME]` is inherited from `[user:root]`.
- A user with no section at all inherits `[user:root]` when they connect.
- Unknown sections/keys, malformed lines and non-positive numbers are **fatal**:
  the server refuses to start rather than guessing.
- Relative paths in the file resolve against the config file's directory.

The effective configuration is printed at startup (and by `--help` on the hub),
so a run is reproducible and assertable in automated tests.

**Client-side environment variables** still exist:

| Variable | Default | Purpose |
|----------|---------|---------|
| `LT_SOCKET` | `$TMPDIR/socket-lt.root` | Unix socket |
| `LT_SERVER_BIN` | *(unset)* | Path to the `localtaskerhub` binary the client launches |
| `LT_SERVICE_NAME` | `intel_laptop` | Name shown in the job list header |

## Migrating from Task Spooler PLUS 2.x

1. **Environment variables** — every `TS_*` variable is now `LT_*`: `TS_SOCKET`→`LT_SOCKET`, `TS_SLOTS`→`LT_SLOTS`, `TS_USER_PATH`→`LT_USER_PATH`, `TS_LOGFILE_PATH`→`LT_LOGFILE_PATH`, `TS_SQLITE_PATH`→`LT_SQLITE_PATH`, `TS_MAXFINISHED`→`LT_MAXFINISHED`, `TS_MAX_WALL_TIME`→`LT_MAX_WALL_TIME`, `TS_SORTJOBS`→`LT_SORTJOBS`, `TS_SAVELIST`→`LT_SAVELIST`, `TS_ONFINISH`→`LT_ONFINISH`, `TS_ENV`→`LT_ENV`, `TS_MAXCONN`→`LT_MAXCONN`, `TS_FIRST_JOBID`→`LT_FIRST_JOBID`, `TS_NO_CPU_BIND`→`LT_NO_CPU_BIND`. The new `LT_SERVER_BIN` selects the server binary.
2. **Database file** — the default is now `localtasker.db` instead of `task-spooler.db`. Stop the server, then `mv task-spooler.db* localtasker.db*` (or point `LT_SQLITE_PATH` at the old file). The schema is otherwise unchanged, but the user column is now named `uid`, so an old database needs `python3 migrate_db.py old.db new.db` (or a manual `ALTER TABLE ... RENAME COLUMN`).
3. **Socket path** — `/tmp/socket-ts.root` is now `/tmp/socket-lt.root`; the error log follows as `<socket>.error`. The stale socket file can be removed once the old server is stopped.
4. **cgroup prefixes** — `TASK_SPOOLER_*` directories are now `LOCALTASKER_*`. Stop the old server before upgrading and sweep the leftovers (v1: `/sys/fs/cgroup/{cpu,freezer,cpuset}/TASK_SPOOLER_*`, v2: `/sys/fs/cgroup/TASK_SPOOLER_*`).
5. **Output files** — new jobs write `lt_out.*` instead of `ts_out.*`. Old files stay readable.
6. **systemd** — `sudo systemctl disable --now task-spooler.service`, install the new unit, then `sudo systemctl enable --now localtasker.service` (`ExecStart=/usr/local/bin/localtaskerhub --daemon`).
7. **CLI** — `--lock-ts` / `--unlock-ts` are now `--lock-lt` / `--unlock-lt`.
8. **Version pairing** — the client and server must be replaced together: the protocol version is 733 and a mismatched pair is rejected.

## User Configuration

Per-user limits are `[user:NAME]` sections in `config.ini`. Usernames are
resolved to Linux UIDs via `getpwnam()`, so no UIDs need to be listed.

```ini
[user:root]     # required; also the default for unlisted users
slots = 10
max_wall_time = 604800

[user:john]
slots = 4
max_wall_time = 7200
```

A user value never exceeds the corresponding `[global]` cap. Omitted keys are
inherited from `[user:root]`, and users with no section inherit all of it.

The config can be refreshed at runtime via `localtasker -X` (root only). The refresh only allows **adding** new users — existing users cannot be removed or have their slots changed.

## How it works

A **server process** (`localtaskerhub`) runs as root, managing jobs in memory and persisting state to SQLite3. **Client processes** (`localtasker`) connect via a Unix socket. The server never executes user commands — clients fork and run jobs themselves, preserving the user's environment, ulimits, and working directory.

```
localtasker (client)  ──Unix socket──▶  localtaskerhub (server daemon)
   │                              │
   fork() + exec(cmd)             │  manages queue, slots, users
   │                              │  persists to SQLite3 (WAL)
   waitpid() → notify server      │
```

On crash, the client auto-reconnects and re-attaches running jobs. On reboot, all job state is restored from SQLite.

### Two binaries

`localtasker` is the client CLI; `localtaskerhub` is the server daemon. The client locates the server binary in this order:

1. `LT_SERVER_BIN` environment variable
2. `localtaskerhub` next to the running client binary (same directory as `/proc/self/exe`)
3. `localtaskerhub` from `PATH`

When no server is listening and the client runs as root, it automatically launches `localtaskerhub` and waits for the socket to come up. `--daemon` / `--only-daemon` exec the server binary in place.

### Cgroups support

Build-time selection:
- `make` — cgroups v1 (`cpu.cfs_quota_us` + `freezer.state`)
- `make CGROUP_V2=1` — cgroups v2 (`cpu.max` + `cgroup.freeze`)

Both provide CPU quota limiting and freezer-based pause/resume.

To check which cgroup version your system supports:
```bash
mount | grep cgroup
# v1 shows: cgroup on /sys/fs/cgroup/cpu, freezer, cpuset ...
# v2 shows: cgroup2 on /sys/fs/cgroup type cgroup2
```

### CPU Binding (LT_CPU_BIND)

Build with `LT_CPU_BIND=1` to detect the NUMA topology automatically and bind each job to the best CPU group. Hyper-Threading siblings are excluded by default; pass `--ht` to include them. Allocations are defragmented automatically after every job finishes, preserving NUMA affinity as far as possible.

### Single-instance guard

The server checks `/proc` on `--daemon` startup: if another instance of the same binary is already running as root, it refuses to start.

### Common problems

- **Server stuck**: remove the socket file (`/tmp/socket-lt.root`), then restart
- **After SIGKILL**: `.db-wal` and `.db-shm` files persist — SQLite auto-recovers on next open
- **After crash**: running jobs lose exit code and signal information

## Manual

See `man localtasker` or run `localtasker -h` for the full command reference.

```
LocalTasker 2.9.0+3+g2907104 - a multi-user job scheduler like slurm.
Build: cgroups v1, cpu-bind off, release
Copyright (C) 2007-2026  Kylin JIANG - Duc Nguyen - Lluis Batlle i Rossell


usage: ./localtasker [action] [-nfd] [-L <lab>] [-D <id>] [cmd...]

Environment Variables:
  LT_SOCKET        : Unix socket path (default: $TMPDIR/socket-lt.root)
  LT_SERVER_BIN    : Path to the localtaskerhub server binary (auto-launch)
  LT_SERVICE_NAME  : Service name (currently: intel_laptop)
  LT_ENV           : Command to gather job info during enqueue
  LT_ONFINISH      : Default on-finish command (overridden by --on-finish)
  LT_SAVELIST      : Crash recovery file for job list
  TMPDIR           : Temporary Output files directory
  Server settings are NOT environment variables -- they come from
  config.ini (LT_SLOTS, LT_MAX_WALL_TIME, LT_FIRST_JOBID,
  LT_LOGFILE_PATH, LT_SQLITE_PATH, LT_MAXFINISHED, LT_MAXCONN and the
  [user:NAME] limits). The hub reads it at startup; see ./config.ini.example.

Long option actions:
  --getenv [var]              Get server environment variable
  --setenv [var]              Set server environment flag
  --unsetenv [var]            Remove server environment flag
  --get-label, -a [id]        Show job label (last added if unspecified)
  --full-cmd, -F [id]         Show full command (last added if unspecified)
  --check-daemon              Verify daemon status
  --count-running, -R         Count running jobs
  --last-queue-id, -q         Show last added job ID
  --get-logdir                Display log directory path
  --set-logdir [path]         Configure log directory
  --serialize, -M [fmt]       Export job list (default/json/tab)
                              Use -M json -J <id> for single job JSON
  --tmp                       Store logs in tmp folder
  --pause [id]                Pause specified job
  --cont [id]                 Resume paused job
  --requeue [id]              Requeue a running/paused job (move to tail)
  --suspend [user]            Pause tasks and lock account
  --resume [user]             Resume tasks and unlock account
  --lock-lt                   Lock server (30 sec; root no timeout)
  --unlock-lt                 Release server lock
  --wtime [time]              Wall time limit (30s, 3.4m, 1.5H, 2d)
  --find-by-pid [pid]         Find job that owns a PID
  --on-finish [tmpl]          Run command after job finishes
                              Placeholders: {jobid} {output} {exitcode} {pid}
                              {label} {command} {realtime} {slots}
  --at [time]                 Schedule: +5m, 14:00, 2025-06-01T14:00
  --no-bind                   Disable CPU binding
  --no-bind-defrag            Disable CPU defrag (server start)
  --n-retry [N]               Max retries if job fails within 15 sec
  --add-wtime [time]          Add/subtract job wall time (root only, negative OK)
  --jobid, -J [id]            Specify job ID for command
  --daemon                    Run as daemon (root only)
  --start-service             Start server as system service (root only)
  --only-daemon               Run as sole daemon, kill competing root instances (root only)

Actions:
  -A              List all users' jobs
  -X              Reload user config (root only, max 100 users)
  -K              Stop server (root only)
  -C              Clear finished jobs
  -l              Show job list (default)
  -S [num]        Get/set max slots (root only)
  -t [id]         Tail last 10 lines
  -c [id]         Show complete output
  -p [id]         Show PID
  -o [id]         Show output file path
  -i [id]         Show job info
  -s [id]         Show job state
  -r [id]         Remove job
  -w [id]         Wait for job completion
  -k [id]         Send SIGTERM
  -T              SIGTERM all jobs (root only)
  -u [id]         Prioritize job
  -U [id-id]      Swap two jobs
  -h, --help      Show this help
  -V              Show version

Job options:
  -B              Exit if queue full
  -n              Discard output
  -O [name]       Set output filename
  -z              Gzip output
  -e              Separate stderr into <output>.err
  -f              Run in foreground
  -d              Run after last queued job
  -D [ids]        Run after specified job IDs complete
  -W [ids]        Run after successful (exit 0) job IDs
  -L [label]      Assign a label
  -N [num]        Request slots (default 1, minimum 1)
```

## History

- Андрей Пантюхин (Andrew Pantyukhin) maintains the BSD port.
- Alessandro Öhler provided the original Gentoo ebuild.
- Alexander V. Inyukhin maintains unofficial Debian packages.
- Pascal Bleser packed the program for SuSE/openSuSE.
- Gnomeye maintains the AUR package.
- Eric Keller wrote a nodejs web server for the task spooler queue.
- Duc Nguyen developed GPU support.
- **Kylin JIANG** transformed Task Spooler into LocalTasker: multi-user architecture with central server, SQLite3 WAL crash recovery, cgroups v1/v2 (CPU limiting, freezer, cpuset NUMA binding), NUMA-aware CPU binding allocator with auto-defrag, wall-time auto-pause, dynamic user management with hot-reload, client auto-reconnect, scheduled execution (`--at`), per-job hooks (`--on-finish`), PID lookup, and hundreds of stability fixes.

## License

LocalTasker is licensed under the **GNU GPL v2** (see the `COPYING` file). It is a derivative work of Task Spooler, so it stays GPL v2: you can fork and modify it, but distributions must keep the license and source-availability obligations. The upstream copyright is retained — the source headers read:

```
LocalTasker - a multi-user job scheduler like slurm.
Copyright (C) 2007-2026 Kylin JIANG - Lluís Batlle i Rossell
```

**Lluís Batlle i Rossell** wrote the original Task Spooler and holds its copyright; **Kylin JIANG** is the current primary author and maintainer of LocalTasker.
