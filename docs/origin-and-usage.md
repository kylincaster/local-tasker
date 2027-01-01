# LocalTasker: origin, rename, and a practical guide

Where the code comes from, why it was renamed to LocalTasker, and how to build,
configure and use it on a shared workstation. Chinese version: `origin-and-usage.zh.md`.

## 1. Where the code comes from

LocalTasker is a fork of **Task Spooler** (`ts`), the single-user Unix job
queue by **Lluís Batlle i Rossell**:

> https://vicerveza.homeunix.net/~viric/soft/ts/

Task Spooler's model is deliberately small: `ts cmd` appends a command to a per-user
queue, and a server process drains that queue one job at a time. The tool is
mature and widely packaged.

The fork grew in a different direction. For a while it went by the name
**"Task Spooler PLUS 2.x"** — the README's migration section still refers
to that name — and the repository has since converged on **LocalTasker**.
The rename itself is a single, explicit commit:

```
8cb6f20 feat: split into client/server binaries and rebrand to LocalTasker
```

Notes for history readers: the repository starts at a commit named `init`
(a fork's history, not upstream's), and the GPL v2 license and the upstream
copyright line were carried over unchanged (section 8).

## 2. Why the rename

The rename is not cosmetic — it follows an architectural change. The single
`ts` binary was split into **two independently linked binaries**:
`local-tasker` (the client CLI) and `local-taskerhub` (the server daemon). A
project named after one binary (`ts`/`tsd`) no longer described the program;
the rebrand commit renamed the whole surface consistently:

| Old (Task Spooler / PLUS) | New (LocalTasker) |
|---|---|
| `ts` / `tsd` binaries | `local-tasker` / `local-taskerhub` |
| `TS_*` environment variables | `LT_*` (server settings later moved to `config.ini`) |
| `TASK_SPOOLER_*` cgroup prefix | `LOCALTASKER_*` |
| `socket-ts` | `socket-lt` |
| `ts_out.*` output files | `lt_out.*` |
| `--lock-ts` / `--unlock-ts` | `--lock-lt` / `--unlock-lt` |
| `ts.1` man page | `local-tasker.1` |
| `task-spooler.service` systemd unit | `local-tasker.service` |
| `ts-guardian.*` tools | `lt-guardian.*` |

Beyond the mechanics, three reasons made the rename the right call:

1. **The semantics changed.** Task Spooler is "a task spooler for one user";
   LocalTasker is "a job scheduler for one machine shared by several users" —
   a central queue, per-user slot limits, crash recovery, cgroups resource
   control. The `ts` name would mislead users into expecting single-user
   Task Spooler behaviour.
2. **Name collision is a real operational problem.** `ts` is mature and
   widely packaged, so on a shared host the real upstream `ts` may already be
   installed: same binary name, same `TS_*` environment variables, same
   `socket-ts` path, same `ts_out` files — the two tools would step on each
   other constantly.
3. **The client/server split should be visible in the names.** One binary is
   what you type; the other is what runs as root.

Net effect: the rename lets both tools coexist on one machine (section 7).

## 3. What changed conceptually

From "one queue per user" to "one scheduler per machine":

```
local-tasker (client)  ──Unix socket──▶  local-taskerhub (server daemon, root)
   │                                        │
   fork() + exec(cmd)                       manages queue, slots, users
   │                                        persists to SQLite3 (WAL)
   waitpid() → reports result               never runs user commands
```

- `local-tasker` is the client CLI. It forks and execs the actual job, which
  therefore runs with the user's own environment, ulimits and working
  directory — it is **not** the scheduler.
- `local-taskerhub` is the server daemon. It runs as **root**, authenticates
  callers via `SO_PEERCRED` on the Unix socket (`/tmp/socket-lt.root` by
  default), and runs a single-threaded `select()` loop. It never executes
  user commands — it only queues, schedules, and records.

Why two binaries: the server must run as root (cgroups, `SO_PEERCRED`) and
keep running while clients come and go. The client owns the job process —
precisely what makes jobs survive a server restart: it keeps `waitpid()`ing
its child, and when the server comes back it reconnects and reports the
result through the `RECONNECT` protocol.

Persistence is SQLite3 in WAL mode: jobs, states and timings survive
crashes and reboots. The wire protocol is version **735** — client and
server must be the same build, so replace the pair together. Resource
control: cgroups v1/v2 CPU quotas, freezer pause/resume, optional
NUMA-aware CPU binding (build-time, `LT_CPU_BIND=1`).

Honest trade-offs: the server needs root; it targets **one machine**, not a
cluster — for a real cluster use Slurm; the only "infrastructure" is one
SQLite file and one `ini` file, which is why it is cheap to run on a
workstation.

## 4. Building

First build on a new machine: run `./make.py`. It detects the host —
CPU/NUMA topology (via hwloc or sysfs), whether the kernel really provides
cgroups v1 or v2, the toolchain, any existing `config.ini` — proposes a
build mode and server configuration, asks you to confirm or adjust each
value (Enter accepts), writes `config.ini` (the server runtime
configuration) and `build-config.mk` (the confirmed `DEBUG` / `CGROUP_V2` /
`LT_CPU_BIND` defaults), and runs `make`.

Afterwards plain `make` is enough; it never re-runs detection. Manual
switches still work and override the generated defaults:

```bash
make DEBUG=1            # non-root test channel, see below
make CGROUP_V2=1        # cgroups v2 backend
make LT_CPU_BIND=1      # NUMA-aware CPU binding
```

Two invariants worth knowing: `make.py` never rewrites the Makefile (it
only generates the gitignored `build-config.mk`, which the Makefile
includes for defaults; command-line variables always win), and every
variant links to the same `./local-tasker` and `./local-taskerhub` filenames
— so after building, check what you actually produced:

```bash
./local-tasker -V
# LocalTasker ... - Build: cgroups v1, cpu-bind off, release
```

The deployed build on the author's machine is **cgroups v1, no CPU
binding**. `make DEBUG=1` is a separate, non-root test channel:
`local-tasker-debug` / `local-taskerhub-debug` with their own socket
(`/tmp/socket-lt.debug`), their own database under `/tmp/localtasker-debug/`,
and cgroups compiled out — for automated tests without root. It is **not**
a release and must not be deployed.

## 5. Configuring

All **server** settings live in `config.ini`, read at startup from the
directory that holds the `local-taskerhub` binary, or from `--config PATH`.
Environment variables are **not** consulted for server settings any more —
one file, one behaviour.

```ini
[global]
LT_SLOTS = 16              # system-wide concurrent slots
LT_MAX_WALL_TIME = 604800  # wall-time cap per job, seconds (604800 = 7 days)
LT_FIRST_JOBID = 1000      # first job ID on a fresh database
LT_LOGFILE_PATH = ./lt_log.txt   # audit log FILE: one line per started job (not a directory)
LT_SQLITE_PATH = ./local-tasker.db   # SQLite database for the queue and finished jobs
LT_MAXFINISHED = 1000      # how many finished jobs to keep in the list
LT_MAXCONN = 1000          # maximum concurrent client connections
LT_RSS_INTERVAL = 5        # RSS sample interval, seconds (0 disables; optional)

[user:root]                # required; root's own limits
slots = 10
max_wall_time = 604800

[user:alice]               # only users listed here may connect
slots = 8                  # max_wall_time inherited from [user:root]
```

Rules, enforced at startup:

- Every `[global]` key above is required, and so is `[user:root]` — it
  defines root's own limits.
- Only users explicitly listed in `config.ini` are admitted; an unlisted UID is
  rejected with "Unauthorized connection" when it connects.
- A key missing from `[user:NAME]` inherits from `[user:root]`; a user value
  above the matching global cap is clamped (and reported).
- Missing or malformed configuration is **fatal** — the server refuses to
  start rather than guessing.

`config.ini` is gitignored because it names real system users;
`config.ini.example` is the tracked template — generate a real one with
`./make.py` or copy the example. Reload user sections at runtime with
`local-tasker -X` (root only; user sections may be reordered, added or edited,
but not removed; global settings stay unchanged). The same reload is available
directly on the hub as `local-taskerhub -X` / `--refresh-config`, and
`local-taskerhub -k` / `--shutdown` stops a running server. Both hub actions
are root-only and do not start a daemon when there is none.

What remains of the environment variables is client-side or crash-handling
only:

| Variable | Purpose |
|---|---|
| `LT_SOCKET` | Unix socket path (default `$TMPDIR/socket-lt.root`) |
| `LT_SERVER_BIN` | path of the `local-taskerhub` binary for auto-launch |
| `LT_SAVELIST` | crash-recovery file for the job list |
| `LT_ONFINISH` | default on-finish command |
| `LT_ENV` | command to gather job info during enqueue |
| `TMPDIR` | fallback directory for output files |

## 6. Using it

### Starting and stopping the server

```bash
sudo ./local-tasker --start-service   # auto-launch the hub and wait for the socket
sudo ./local-taskerhub --daemon       # or start the hub directly
sudo ./local-tasker -K                # stop the server
```

### Option cheat-sheet

| Task | Command |
|---|---|
| Submit a job | `local-tasker sleep 30`, `local-tasker make -j8` |
| List my jobs | `local-tasker -l` |
| List all users' jobs | `local-tasker -A` |
| Info / state / pid / output path | `local-tasker -i [id]`, `-s [id]`, `-p [id]`, `-o [id]` |
| Tail last 10 lines | `local-tasker -t [id]` |
| Full output | `local-tasker -c [id]` |
| Remove / kill a job | `local-tasker -r [id]`, `-k [id]` (SIGTERM) |
| Wait for a job (recommended) | `local-tasker --wait-time 300 cmd`, `local-tasker -J [id] --wait-time 300` |
| Clear finished jobs | `local-tasker -C` |
| Request slots | `local-tasker -N 8 make -j8` |
| Get/set max slots | `local-tasker -S`, `local-tasker -S 20` (root) |
| Label a job | `local-tasker -L train sleep 30`; read back with `-a [id]` |
| Depend on a job | `local-tasker -D 1001 tar czf out.tgz out/` |
| Wall-time limit | `local-tasker --wtime 30s cmd` (also `3.4m`, `1.5H`, `2d`) |
| Add/subtract wall time | `local-tasker --add-wtime 1h -J 1000` (root; negative allowed) |
| Pause / resume / requeue | `--pause [id]`, `--cont [id]`, `--requeue [id]` |
| Scheduled start | `local-tasker --at +5m cmd` (also `14:00`, `2025-06-01T14:00`) |
| On-finish callback | `local-tasker --on-finish 'echo {jobid} {exitcode}' cmd` |
| Export the list | `local-tasker -M json`, `-M tab`, `-M default` |
| Reload user config | `local-tasker -X` (root) |
| Suspend / resume a user | `local-tasker --suspend bob`, `--resume bob` (root) |
| Find the job owning a PID | `local-tasker --find-by-pid 12345` |

When you need to wait for a job, prefer `--wait-time` over `-w` or polling: it
supports a bounded timeout, receives state changes as server notifications, and
prints the full `-i` detail for the job's current state on completion or
timeout. A timeout never cancels or kills the job. Plain numbers are seconds;
unit suffixes `s`, `m`, `h`, `d`, `w` and combinations are accepted. The option
can be placed before or after a newly submitted command. The legacy `-w [id]`
only blocks until the job finishes and has no timeout or detailed state output.

Details worth knowing: submission answers `New JobID: N`; a labelled job
gets its output file named after the label (`train-resnet.1000`), an
unlabelled job gets `lt_out.<jobid>`; with `-e`, stderr goes to a separate
`<output>.err`. The `--on-finish` template may use these placeholders:
`{jobid} {output} {exitcode} {pid} {label} {command} {realtime} {usertime}`
`{systime} {pausetime} {start_time} {enque_time} {end_time} {slots}`.

### Example session

A workstation (service name `intel_laptop`), two users — `alice` (8 slots)
and `bob` (4 slots) — global `LT_SLOTS = 16`. Output trimmed for readability.

```console
# alice queues a training run: 8 slots, at most 4 hours, labelled
alice@ws:~$ local-tasker -N 8 --wtime 4h -L train-resnet python train.py --epochs 40
New JobID: 1000

# bob queues a small build
bob@ws:~$ local-tasker make -j4
New JobID: 1001

# the machine-wide view (-A lists all users' jobs; -l is your own list)
alice@ws:~$ local-tasker -A
[intel_laptop]
ID   State     Proc.  User    Label         Time    Command              Log [run=9/16 56.25%]
1000 running   8      alice   train-...   15.00s   python train.py ...  | /home/alice/train-resnet.1000
1001 running   1      bob     (..)          2.00s   make -j4             | /home/bob/lt_out.1001

# tail the training log
alice@ws:~$ local-tasker -t 1000
epoch 39/40 loss=0.60
epoch 40/40 loss=0.59

# bob wants the tarball built only after his make finished
bob@ws:~$ local-tasker -D 1001 tar czf out.tgz out/
New JobID: 1002

# alice waits up to 5 minutes for the training; timeout returns current state
alice@ws:~$ local-tasker -J 1000 --wait-time 5m

# root keeps the machine in order
root@ws:~# local-tasker --suspend bob    # pause bob's jobs and lock his account
root@ws:~# local-tasker --resume bob
root@ws:~# local-tasker -X               # re-read config.ini after editing users
```

The `[run=9/16 56.25%]` header field is live global slot usage (8 + 1 of
16). Exit status, timings and output stay queryable afterwards (`-i`, `-c`,
`-M json -J <id>`) until cleared or pushed out by `LT_MAXFINISHED`.

## 7. Coexisting with upstream Task Spooler

The rebrand touched every shared namespace, so LocalTasker and the real Task
Spooler can be installed and run on the same machine at the same time:

| Namespace | Upstream Task Spooler | LocalTasker |
|---|---|---|
| binaries | `ts`, `tsd` | `local-tasker`, `local-taskerhub` |
| env vars | `TS_*` | `LT_*` (server settings in `config.ini`) |
| socket | `socket-ts` | `socket-lt` (`/tmp/socket-lt.root`) |
| output files | `ts_out.*` | `lt_out.*` |
| database | `task-spooler.db` | `local-tasker.db` |
| cgroup dirs | `TASK_SPOOLER_*` | `LOCALTASKER_*` |
| man page | `ts(1)` | `local-tasker(1)` |
| systemd unit | `task-spooler.service` | `local-tasker.service` |

Migrating from "Task Spooler PLUS 2.x"? The README has a dedicated checklist:
the environment-variable map, the database rename (including the `uid`
column migration via `tools/migrate_db.py`), the socket path, leftover
`TASK_SPOOLER_*` cgroup directories, the systemd unit swap, and the
protocol pairing — client and server must be replaced together.

## 8. License and credits

LocalTasker is a derivative work of Task Spooler and is licensed under the
**GNU GPL v2** (see the `COPYING` file). Two consequences: derivative works
stay GPL v2 — you can fork and modify, but distributions must keep the
license and source-availability obligations — and the upstream copyright
is retained. The source headers read:

```
LocalTasker - a multi-user job scheduler like slurm.
Copyright (C) 2007-2026 Kylin JIANG - Lluís Batlle i Rossell
```

**Lluís Batlle i Rossell** wrote the original Task Spooler and holds its
copyright; **Kylin JIANG** is the current primary author and maintainer of
LocalTasker. If you distribute binaries, ship the license text and the
copyright notices with them — none of this would exist without the upstream
project, and the fork keeps its license and copyright line for that reason.
