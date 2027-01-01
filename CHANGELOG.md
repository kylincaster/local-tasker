# LocalTasker Changelog

All notable changes to LocalTasker.

## [Unreleased]

### Changed — cgroups v2 hardening and unprivileged v2 selftest

- cgroup v2 controller detection now matches whole tokens (`cpu` no longer
  matches `cpuset`), skips controllers already enabled in `subtree_control`,
  and verifies propagation individually.
- v2 CPU quota ordering is explicit: `cpu.max` is written before the PID is
  attached to `cgroup.procs`, so `execute.c` cannot fork the job before the
  quota exists. Slot count is normalized to at least 1.
- v2 CPU binding writes cpuset.cpus/mems with checked write results and keeps
  PID attachment in `cgroups_v2_cpu()` (avoiding the pre-quota race); the
  cpuset shrink guard remains enforced.
- Debug builds now fully disable CPU binding, restart cgroup recovery, defrag
  cgroup I/O and the MPI PID Cleaner, and `cgroups_collect_members()` reports
  unavailable (-1) instead of an empty set. A debug server therefore cannot
  scan, clean or misclassify a production root server's cgroups.
- Cgroup paths are centralized through `LT_CGROUP_ROOT` (default
  `/sys/fs/cgroup`) so tests can compile the real code against a fake tree.
- New `tools/cgroups-v2-selftest.sh`: unprivileged fake-v2-tree test covering
  CPU quotas, cpuset binding/shrink guard, freeze/thaw, MPI membership PID
  collection (`cgroup.procs`), cleanup and restart recovery.
- New `tools/cgroups-v2-root-selftest.sh`: real root/cgroups v2 end-to-end test
  covering CPU quota, cpuset binding, PID acquisition (`-i`, JSON, `--find-by-pid`,
  `cgroup.procs`), pause/resume via real freezer (verified by frozen CPU time),
  paused/running job crash/restart recovery, and MPI PID Cleaner ownership and
  cleanup. Verified on a cgroups v2 host: 51 checks, all passing.
- Fixed a stale-socket unlink race: `local-tasker` probing an old refused socket
  could unlink the newly bound server socket and make it unreachable; stale
  socket removal now happens only in the server startup path. `RECONNECT` now
  also accepts restored `PAUSE` and `ABNORMAL` jobs.
- `make.py` now explicitly refuses Python 2.7 and only supports Python 3
  (implementation moved to `make_impl.py`; `make.py` remains the entry point and
  importable module).

### Added — `--clear-finished-jobs`, config.ini service name, SQLite setup hints

- New separate `--clear-finished-jobs` action (distinct from the historical
  `-C`). For a normal user it clears only their own finished jobs; if any of
  those carry a work-tree tag it prompts yes/no, and answering no still clears
  the untagged ones. Root clears all finished jobs without prompting. The
  result reports how many finished jobs were deleted.
- `LT_SERVICE_NAME` is now a required, non-empty `[global]` key in `config.ini`
  (instead of an environment variable); `make.py` proposes and writes it.
- `make.py` probes SQLite and, when the development package is missing, prints
  likely install commands for Debian/Ubuntu, Fedora/RHEL, Arch, openSUSE,
  Alpine, Gentoo and Void.
- Protocol version is now **737** (appended `CLEAR_FINISHED_JOBS` /
  `ANSWER_CLEAR_FINISHED_JOBS`; client and server must be rebuilt together).

### Added — `--wait-time`: bounded wait with live state notifications

- New `--wait-time <dur>` option. It works in two forms:
  - Submit and wait: `local-tasker --wait-time 300 CMD` (the option may appear
    before or after the command; everything after `--` is left to the command).
  - Wait for an existing job: `local-tasker -J <id> --wait-time 300`.
- After completion, failure, kill or timeout, the command prints the same
  detailed output as `-i <id>`. On timeout it always returns the current job
  state (queued, running, paused, finished, ...), with state-appropriate
  details; a timeout never cancels or kills the job. Already-finished jobs
  return immediately, and a missing job reports an error with a non-zero exit.
- Job state changes are pushed by the server over the Unix socket via the new
  `WAIT_STATE` / `STATE_CHANGED` messages rather than client polling. Multiple
  clients can wait on the same job with independent connections and timeouts;
  disconnecting one waiter only removes its own registration.
- The time argument uses the existing duration parser: plain numbers are
  seconds, and unit suffixes `s`, `m`, `h`, `d`, `w`, decimals and combinations
  (for example `1s`, `0.5m`, `1m30s`) are accepted.
- For a newly submitted job with `--wait-time`, a detached driver process keeps
  the job connection (`RUNJOB` / `ENDJOB`) while the submitting client waits on
  a separate connection and then reuses the existing `INFO` request/output path.
- Prefer `--wait-time` instead of `-w` or polling whenever waiting for a job.
- Protocol version is now **735** (the `struct Msg` layout is unchanged;
  `WAIT_STATE` and `STATE_CHANGED` were appended). Client and server must be
  rebuilt and replaced together.

### Added — work-tree tag isolation

- Jobs accept an opaque `--work-tree <tag>` permission tag, stored per job
  (SQLite `work_tree` column, added in place for existing databases).
- Pause, resume, requeue, remove, kill and the bulk operations `-T`, `-C`, `-u`
  and `-U` enforce the tag in the scheduler core. A tagged job requires the
  matching `--work-tree`; untagged jobs keep the historical unrestricted
  behaviour.
- `--unlock-tag[=<credential>] <jobid>` is a standalone action whose only effect
  is removing that job's tag. It cannot be combined with another action and is
  not a permission bypass. Root may omit the credential.
- `[user:NAME] credential = ...` in `config.ini` sets the per-user credential
  accepted by `--unlock-tag`; when absent the default is `user:<name>` and
  `--show-credential` prints it.
- `-l` still shows every job by default; `--work-tree <tag>` filters the list
  (visibility only), and tagged job IDs get a trailing `#` (`1001#`). `-i`
  reports `Work tree: Tagged|Untagged`; the tag value is never displayed.
- Protocol version is now **735** (the work-tree fields arrived in 734; 735
  appended `WAIT_STATE` / `STATE_CHANGED` for `--wait-time`); client and server
  must be replaced together.
- New `tools/worktree-selftest.sh` (debug channel) covers matching/mismatched
  tags, unlock credentials, filtering, untagged compatibility, bulk operations
  and restart persistence.

### Changed — `LT_LOGFILE_PATH` is now always a file

- `LT_LOGFILE_PATH` must name the per-job audit log **file**, default
  `./lt_log.txt`. A directory (or a trailing `/`) is now rejected at config
  load with a clear error. Previously a directory was accepted by the config
  and then silently swallowed every job line, because `write_logfile()` opens
  the value with `fopen(path, "a")`.
- The per-job line is appended when a job **starts** (`RUNJOB_OK`), not when it
  finishes: `[id] user P:<slots> <label> Pid: <pid> CMD: ... @ <timestamp>`.
  The parent directory is created automatically. Job stdout/stderr files are
  unrelated and still go to the submit cwd (or `--tmp`).
- Removed the legacy `--get-logdir` / `--set-logdir` commands and the
  directory/file detection (`config_logfile_path_is_dir`, global `logdir`).
  Their protocol enum slots stay reserved so message numbering is unchanged.

### Added — hub control: `-k/--shutdown`, `-X/--refresh-config`

- `local-taskerhub -k` / `--shutdown` asks the running server to exit.
- `local-taskerhub -X` / `--refresh-config` re-reads the config file's user
  sections directly, without going through the client binary. Both actions are
  root-only and never start a daemon when none is running.
- Runtime refresh (`local-tasker -X` or `local-taskerhub -X`) now actually
  re-reads `config.ini` instead of rebuilding from stale in-memory values. User
  sections may be reordered, added or edited (slots / max_wall_time), and a
  configured user may not be removed. Global settings are fixed at startup and
  are never changed by a refresh. A malformed edited file is reported to the
  caller and leaves the running server's state untouched (non-fatal reload).

### Added — lightweight resource monitoring (`-i`)

- `local-tasker -i [id]` now also reports whole-job resource usage in a compact
  `Resource: Wall ... | CPU ...` summary with indented `CPU`, `RSS` and `VIRT`
  lines. CPU user/system/total and efficiency are shown; efficiency is not
  clamped (MPI can exceed 100%).
- CPU counters come from the job cgroup (`cpuacct` on v1, `cpu.stat` on v2), so
  they cover every MPI rank, child and thread. The accounting cgroups are
  created before the freezer cgroup, before the command is forked.
- RSS is sampled at a low frequency from the memory cgroup. The interval is
  configurable with the optional `LT_RSS_INTERVAL` key (default 5 s; 0
  disables sampling). Average is computed from the samples actually taken;
  peak is the largest sampled value.
- Resource values are stored in new `res_*` columns on `Jobs`/`Finished` and
  survive a server restart; `-M json` emits the measured fields too.
- Missing controllers degrade to "not available" instead of failing a job.
- `tools/resource-selftest.sh` exercises the cgroups v1 paths end to end in a
  user namespace. The cgroups v2 paths are verified by
  `tools/cgroups-v2-selftest.sh` and on a real unified hierarchy by
  `tools/cgroups-v2-root-selftest.sh`.

### Added — `make.py`: host detection, config generation, build defaults

First-run setup now starts from `./make.py` instead of a bare `make`:

```
scan the host -> CPU topology, cgroups v1/v2, toolchain, config.ini
             -> report + proposal (recommended mode marked)
             -> confirm or adjust each value (Enter accepts)
             -> write config.ini and build-config.mk
             -> run make
```

- Detection covers CPU/NUMA topology (hwloc when installed, sysfs otherwise),
  the cgroup backend the kernel really provides, and toolchain availability
  (compiler, `sqlite3` headers, `make`, `python3`, `hwloc`).
- A build mode the host cannot run is reported as unavailable **with the
  reason** rather than being offered and failing later.
- Writes `build-config.mk` (gitignored) with the confirmed `DEBUG` /
  `CGROUP_V2` / `LT_CPU_BIND` defaults; the Makefile `-include`s it.
- Validates `config.ini` using the same rules as `config.c` before writing, and
  patches values in place so hand-written comments and layout survive.
- `--yes`, `--mode`, `--dry-run`, `--no-make`, `--no-clean`, `--force-clean`,
  `-j` for non-interactive and scripted use.
- The build step runs `make clean` before `make` by default, so a variant
  switch cannot reuse stale objects. A running hub is never killed silently:
  interactive runs ask, and `--yes` skips the clean unless `--force-clean`.

### Changed — Makefile: `build-config.mk` defaults, real booleans

- The Makefile is never rewritten by `make.py`; it keeps all build logic and
  only takes defaults from `build-config.mk`.
- `make` works unchanged when `build-config.mk` is absent.
- The three switches are now genuine booleans (`1/true/yes/on` vs
  `0/false/no/off`). Command-line values always override the generated defaults.

### Fixed

- **`make DEBUG=0` built a debug binary.** `ifdef DEBUG` only tests for a
  non-empty value, so `DEBUG=0` enabled the debug channel and overwrote
  `local-tasker-debug`/`local-taskerhub-debug`.
- **`make CGROUP_V2=0` compiled the v2 backend.** Same cause; on a cgroups v1
  host the resulting server refused to start.
- **`LT_CPU_BIND=1` did not compile with `gen_topology_reviewed.py`.** The
  generated `topology.h` lacked `MAX_GROUPS_PER_NODE`, which `cpu_bind.h`
  requires for `group_ids[]`.
- **`VARIANT_MARKERS` missed `obj-*-debug`**, so a stale debug binary could
  survive a variant switch without re-linking. Now collected by wildcard.
- **`config.ini` rejected inline comments**, the standard INI form:
  `LT_SLOTS = 16   # note` failed with "must be a positive integer". A `#` or
  `;` after whitespace now starts a comment; one without preceding whitespace is
  kept, so paths may still contain `#`.

### Changed — `config.ini` is machine-local

`config.ini` names real system users, so it is now gitignored; the tracked
template is `config.ini.example`.

### Added
- **`-e` (separate stderr)** — writes the job's stderr to `<output>.err` next to
  the output file (e.g. `lt_out.1000.err`). This is a fresh client-side
  implementation: the path is derived from the output path actually used (after
  the `$TMPDIR` / `/dev/null` fallback), it is not part of the wire protocol
  (`-l` still reports only the output file), `-z` gzips only the output file,
  and `-n` makes `-e` a no-op. If the `.err` file cannot be created the client
  warns and stderr stays merged. Default behaviour is unchanged (merged).
  The option is lowercase; the old uppercase `-E` stays unsupported, and a
  trailing `-E` after the command is still rejected with a message pointing at
  `-e`.

## [v2.9.0] — 2026-Q4

### Changed — BREAKING: server configuration moved to `config.ini`

All server settings now come from a single INI file read at startup, instead of
a mix of environment variables. There is no environment-vs-file precedence:
environment variables are no longer consulted for server configuration.

```ini
[global]
LT_SLOTS = 16
LT_MAX_WALL_TIME = 604800
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./logs
LT_SQLITE_PATH = ./local-tasker.db
LT_MAXFINISHED = 1000
LT_MAXCONN = 128

[user:root]        # required; also the template for unlisted users
slots = 10
max_wall_time = 604800
```

- **Action required on upgrade:** create `config.ini` next to `local-taskerhub`
  (an example ships with the source). The server refuses to start without it —
  it will not fall back to defaults.
- `[global]` and `[user:root]` are mandatory and every global key must be
  present. Unknown sections/keys, malformed lines and non-positive numbers are
  fatal.
- Per-user limits move from `user.txt` into `[user:NAME]` sections. A key
  omitted there is inherited from `[user:root]`, and a user with no section at
  all inherits `[user:root]` on connect. Values above the matching global cap
  are clamped (and reported).
- `--config PATH` selects an alternative file; the default is
  `<exe dir>/config.ini`.
- The effective configuration is printed at startup, which makes runs
  reproducible and assertable in automated tests.
- Removed: `user.txt`, `LT_USER_PATH`, and server-side `LT_SLOTS`,
  `LT_MAX_WALL_TIME`, `LT_FIRST_JOBID`, `LT_LOGFILE_PATH`, `LT_SQLITE_PATH`,
  `LT_MAXFINISHED`, `LT_MAXCONN`, `LT_SORTJOBS`.
- Remaining environment variables are client-side or crash-handling only:
  `LT_SOCKET`, `LT_SERVER_BIN`, `LT_SERVICE_NAME`, `LT_SAVELIST`, `LT_ONFINISH`,
  `LT_ENV`, `TMPDIR`.

### Fixed
- The per-user `max_wall_time` now actually binds: the effective limit is
  `min(requested, user limit, global limit)`.
- Relative `LT_LOGFILE_PATH` / `LT_SQLITE_PATH` resolve against the config
  file's directory, not the server's working directory (the server chdirs to
  the socket directory, which previously put logs in the wrong place).
- `LT_LOGFILE_PATH` pointing at a directory no longer creates a stray directory
  in the parent; the log directory is created when missing.

### Added
- `tools/config-selftest.sh` — 24 cases covering defaults, inheritance,
  clamping and every documented failure mode.

## [v2.8.0] — 2026-Q3

### Added
- **`--requeue <jobid>`** — manually requeue a running or paused job. Calls
  `s_relegate_job()` (same as automatic timeout) to pause the job, set negative
  wall_time, mark PAUSE, then moves it to the end of the queue. The job will be
  automatically retried after the cooldown period.
- **`s_relegate_job()`** — extracted from `check_timeout()`; pauses a RUNNING job,
  sets `wall_time = -|wall_time| - 86400`, marks `state = PAUSE`. Shared between
  automatic timeout and manual `--requeue`.
- **Orphan QUEUED auto-cleanup** — `s_cleanup_orphan_queued()` scans `active_jobs`
  for QUEUED jobs with `client_socket <= 0` (no client connected) and removes them
  via `s_delete_job()`. Triggered once ~30 minutes after server start from
  `server_loop()` using a `static` timer variable — no thread, no pipe, no extra
  socket needed.
- **`movebottom_DB()`** — new SQLite helper (sqlite.c) sets a job's `order_id` to
  `max(order_id) + 1`, effectively moving it to the end of the queue. Used by
  timeout and cleanup paths to keep DB order consistent with runtime order.
- **Timeout order_id sync** — `s_check_timeout()` now calls `movebottom_DB()`
  after moving a timed-out job to the back of `active_jobs`, so
  `SELECT ... ORDER BY order_id` matches the runtime queue after restart.

### Changed
- **Removed `-E` (separate stderr)** — the option never worked (it required an
  argument, so `ts -E cmd` failed and no `.e` file was ever written). stderr is
  always merged into the job's output file/pipe. `-E` is now reported as an
  unknown option. (Superseded in Unreleased: a working lowercase `-e` was added
  on top of the existing output-path fallback.)
- **State label "timeout" → "requeue"** — PAUSE jobs with negative wall_time
  (timeout-wait) are now displayed as `requeue` in `ts -l` output, reflecting
  that they will be automatically retried after the cooldown.

### Fixed
- **`s_delete_job()` DB leak** — `s_delete_job()` (called from
  `clean_after_client_disappeared()` and `remove_connection()`) now calls
  `delete_DB(jobid, "Jobs")` before `destroy_job()`. Previously, QUEUED jobs
  removed after RECONNECT + second disconnect were deleted from memory but not
  from SQLite "Jobs" table, causing them to reappear on the next restart.
- **`get_order_id()` always returns 0 for new jobs** — `get_order_id()` used
  `sqlite3_exec` with a callback, which could not distinguish "no row found"
  (new job not yet inserted) from "`order_id` is zero". This caused `edit_DB()`
  to skip the `max_order_id + 1` fallback, assigning `order_id = 0` to all new
  jobs. `ORDER BY order_id` then returned jobs in arbitrary order after restart.
  Fixed by rewriting with `sqlite3_prepare_v2` / `sqlite3_step` so that the
  absence of a row correctly sets an error code.
- **`s_hold_job()` pause conversion for timeout-wait jobs** — when a job was in
  "timeout wait" state (`wall_time < 0`, paused due to insufficient slots on
  retry), `s_hold_job()` did not clear the negative wall_time, leaving the job
  stuck. Now converts to a proper user pause by making `wall_time` positive and
  syncing to DB.
- **`s_cont_job()` DB wall_time sync** — when retry fails due to insufficient
  slots, the negative wall_time is now also written to the DB via
  `update_field_int64()`.

### Fixed
- **`-N` accepts zero/negative slots from the client** — a job with fewer than
  one slot satisfies every `busy + n > max` comparison and silently bypasses
  the per-user slot quota. `-N <n>` with `n < 1` is now rejected client-side
  (`Error: -N requires a positive number of slots (got 0).`, exit 1). The
  server-side `normalize_num_slots()` is kept as a safety net for old clients.
- **`-c` dumped raw gzip bytes for `-z` jobs** — `-c` now detects the gzip
  magic (`1f 8b`) on regular files and pipes the file through `gzip -dc`
  (fork+exec, no new link dependency). If `gzip` is missing the raw file is
  shown with a warning. `-t` keeps the old raw behaviour and prints a hint.
- **`-M tab -J <id>` ignored `-J`** — the TAB branch now looks the job up
  (active, then finished) and prints a single row; a missing id prints nothing.
- **State name mismatch: `finished` vs `failed`** — `exit != 0` jobs were
  `failed` in `-l`/`-M tab` but `finished` in `-s`/`-i`/`-M json`. The
  user-facing name is now produced by `jstate2string_user()` /
  `jstate2string_user_ex()` (jobs.c) and used by all four commands.
  `ANSWER_STATE` carries the extra "failed" flag next to the unchanged
  `enum Jobstate`, so `-s` needs no second round-trip. JSON state strings lost
  their `-l` padding (`"running "` → `"running"`).
- **Zero exit status on error paths** — `-F <unknown jobid>`,
  `--getenv <unset var>` and `--requeue <job that is not running/paused>` now
  exit non-zero. `-F` reports `Error: job N not finished or not running.` so the
  client can recognise the failure without a new message type.
- **`--setenv` never reached the job environment** — the server remembers the
  names set by `--setenv` and ships `NAME=VALUE\n` lines with `RUNJOB`; the
  client merges them with `setenv()` before forking the job.
- **`--on-finish {output}` was always empty** — `command_line.rt_output` was
  only filled when `on_finish_cmd` happened to be set inside `run_parent()`;
  it is now stored unconditionally from the output filename.
- **`-N 0` warning also printed to stdout** — removed the duplicate `printf`
  in `s_newjob()`; only the `.error` warning remains for old clients.
- **`s_get_env()`/`s_set_env()`/`s_unset_env()` could `error()` on a bad
  request** — they now warn and return instead of aborting the whole server.

### Protocol
- **`PROTOCOL_VERSION` 732 → 733** — two additions, both backward compatible
  for clients that only read the enum/flags: `RUNJOB` may be followed by
  `NAME=VALUE\n` lines (byte count in `m.u.runjob.env_size`, `--setenv`
  variables for the job) and `ANSWER_STATE` uses `m.u.state_info`, which keeps
  `enum Jobstate` at offset 0 and appends a `failed` flag. `sizeof(struct Msg)`
  is unchanged. A pre-733 client would desync on the trailing RUNJOB bytes, so
  the version check must reject it — client and server must be from the same
  build.

## [v2.7.0] — 2026-Q3

### Added
- **Health check for RUNNING jobs** — `s_check_running_health()` runs every 10s in the server loop. Jobs RUNNING for ≥5 minutes are checked: if output log is empty AND no child processes, the job transitions to `ABNORMAL` state and its slots are freed. Health status is in-memory only (`health_state` field on `struct Job`: 0=UNCHECKED, 1=NORMAL, 2=ABNORMAL).
- **`ABNORMAL` job state** — new `enum Jobstate` value for jobs found stuck by the health checker. State is visible in `ts -l` output. Slot quotas are released. Does not freeze cgroup — `ts -k` works as usual.
- **`--add-wtime` negative values** — `parse_time()` no longer rejects negative durations. Use `--add-wtime -30m` to reduce a job's wall-time.

### Fixed
- **Dead job auto-cleanup** — `s_update_slots_usage()` now scans for dead PIDs (RUNNING/PAUSE/ABNORMAL) and moves them to finished via `job_finished()`. Triggers on every `ts -l` and job submission.
- **PAUSE job restoration on restart** — `s_add_job()` detects RUNNING jobs with `pause_time > 0` in the DB and restores them as PAUSE. If the PID is dead, the job is cleaned up instead of restored as a zombie.
- **`parse_time()` type safety** — output parameter changed from `time_t*` to `int64_t*` (matching `command_line.wall_time` type). Added ±1000-day boundary check.
- **`s_add_wtime()` overflow protection** — explicit INT64_MAX check before addition prevents wall-time integer overflow.

## [v2.6.7] — 2026-Q2

### Changed
- **Async CPU bind defrag: self-contained I/O thread** — the defrag thread receives a complete copy of all needed data (jobid, pid, state, is_sleep, pre-formatted cpuset/mems strings) instead of referencing main-thread `struct Job*` or `struct CpuAlloc*` pointers. The thread does all cgroup I/O via raw `open/write/close` — never calls public cgroup functions. This eliminates any possible data race between the main thread and the I/O thread.
- **Wait, don't bail** — `cpu_bind_defrag_start()` now calls `cgroup_io_wait_if_busy()` before spawning a new defrag thread, so concurrent defrag requests block briefly instead of being dropped. All gating checks (`cpu_bind_alloc_is_locked`, retrigger flags) removed from jobs.c, server_user.c, and server.c — operations are unconditional, with wait inside cgroup I/O functions.
- **Removed `in_defrag_io_thread` TLS flag** — no longer needed since the defrag thread never enters the public cgroup functions.

## [v2.6.5] — 2026-Q2

### Added
- **`--n-retry N`** — retry failed jobs up to N times inside `run_child` if the command exits with error within 15 seconds (exec failures 126/127 excluded)

### Fixed
- **`ts -A` crash** — `s_list` with NULL user now correctly shows all users' jobs instead of crashing in `s_user_status`

## [v2.6.4] — 2026-Q2

### Changed
- **`cpu_bind_defrag()` re-enabled`** — auto-defrag after each job finishes, with `--no-bind-defrag` server flag to disable (root only, for MPI workloads)

## [v2.6.3] — 2026-Q2

### Changed
- **Jobid init refactored** — robust startup with duplicate prevention
  - `init_jobids_DB()`: validates seed against existing Jobs/Finished tables, bumps if needed
  - `get_jobids_DB()` → valid (>0) → use directly; invalid → full scan + fallback to `TS_FIRST_JOBID` / 1000
  - `set_jobids_DB()`: lightweight runtime write (no scan)
  - `Global` table `INSERT OR IGNORE` to avoid UNIQUE constraint on restart
  - `[set_jobids_DB]` error output now includes return code

### Fixed
- `gen_topology.py`: summary shows recommended strategy alongside generated files

## [v2.6.2] — 2026-Q2

### Changed
- **JSON output** (`-M json`) expanded to match `-i` info fields (times, CPU bind, dependencies, etc.)
- **`-M json -J <id>`** filters JSON output to a single job (reuses existing `--jobid` / `-J`)

### Removed
- **Mail subsystem** — `mail.c`, `mail.h`, `mymail.sh`, ssmtp/sendmail integration removed
  - `-m` CLI option removed; use `--on-finish` hook for notifications
  - `TS_MAIL_FROM`, `TS_MAIL_TIME` env vars removed
  - `TS_ONFINISH` retained as default on-finish command (overridden by `--on-finish`)
- **Legacy `TS_ONFINISH` hook** (`hook_on_finish` wrapper) removed; `--on-finish` is the only callback path

### Fixed
- `run_on_finish`: simplified from `fork+execl("/bin/sh",...)` to `system()`

## [v2.6.1] — 2026-Q2

### Changed
- **`cpu_bind_defrag()` refactored** — two-phase NUMA-aware defrag:
  - Phase 3: reassign jobs on their original `primary_node` first (NUMA affinity preserved)
  - Phase 4: cross-node merge for remaining jobs
  - Callback pattern removed; directly calls `cgroups_freeze_job` / `cgroups_set_cpuset` / `cgroups_thaw_job`
- **`cpu_bind_alloc_init()`** now takes `jobid`; `cpu_owner[]` tracks real job IDs throughout allocation
- **`cpu_bind_post_alloc()`** called in both initial allocation and defrag paths (sort + validate)
- **`gen_topology.py`** — generates `.h` files for ALL non-trivial strategies at once
  - New `#define MAX_GROUPS_PER_NODE` in every output
  - Skips trivial strategies (count == cores, or count == PUs with `--ht`; except `by_core`)
  - Skips duplicate strategies (identical group topologies)

### Fixed
- `cgroups_set_cpuset`: create cgroup v2 directory before writing `cpuset.cpus`
- `cpu_bind_defrag`: memory leak on early return (all quality=0)
- `cpu_bind_defrag`: frozen jobs lost due to `jobs[n]` overwrite bug

### Removed
- `cpu_bind_pause_fn` / `cpu_bind_update_fn` / `cpu_bind_resume_fn` typedefs (no longer used)
- `defrag_pause_job` / `defrag_update_cpuset` / `defrag_resume_job` callbacks in `jobs.c`

## [v2.6.0] — 2026-Q2

### Changed
- **`cpu_bind_defrag()`** auto-triggered after each job finishes
- **`gen_topology.py` rewritten**: uses `hwloc-calc` CLI instead of parsing `lstopo` XML
  - All topology queries follow top-down hierarchy (`type:i → Core → PU`)
  - Precomputed `core_pu_map` and `core_node_map` at startup, shared across all strategies
  - `build_groups` skips `hwloc-calc` when count == total_cores (by_core or 1:1 cache mapping)
  - Auto-select targets average cores/group closest to 4 (tie-break: `by_l2 → by_core → by_l1 → by_l3 → by_numa`)
  - MAX_GROUPS raised from 32 to 128

### Fixed
- `main.c`: missing newline in `TS_MAXCONN` help output

### Removed
- `upgrade_db.py` — no longer needed

## [v2.5.1] — 2025-Q3

### Changed
- Unified option naming: all long options use dashes (`--get-label`, `--add-wtime`, etc.)
- Server startup output: `key : value` format, PID shown, `[ENV_VAR]` retained
- Help text format: consistent `[param]` style, comma-separated short options
- Removed `pip install hwloc` reference (uses `lstopo` directly)

### Added
- `ts-guardian.sh` / `ts-guardian.conf` — non-system process freezer daemon
- `login-check.sh` — user session audit tool

### Fixed
- CLAUDE.md: restored missing Cgroups support section, corrected user.txt example

## [v2.5] — 2025-Q3

### Added
- **CPU binding allocator** (`TS_CPU_BIND` compile switch)
  - NUMA-aware topology-based CPU allocation
  - cgroups cpuset v1/v2 integration
  - HT exclusion (default) or inclusion (`--ht`)
  - Restart recovery from cgroup filesystem
  - `gen_topology.py` — auto-detect system topology via `lstopo`
  - `--no-bind` — disable CPU binding per-job or server-wide
- **`upgrade_db.py`** — SQLite schema upgrade tool for older databases
- **Human-readable memory** in `ts -i` (auto KB/MB/GB)

### Changed
- `cgroups_create_job()` uses `num_slots` directly instead of `num_allocated`
- cpuset cgroup created before freezer cgroup (correct init order)
- `ts -i` shows `CPU: free` for jobs without binding
- Memory display in `ts -i` now auto-scales (KB/MB/GB)
- PROTOCOL_VERSION bumped to 732 (`no_cpu_binding` field in NEWJOB)

## [v2.4] — 2025-Q2

### Added
- **`--at` scheduled execution**: delay jobs with `+5m`, `14:00`, `2025-06-01T14:00`
  - Client sends schedule_time, server persists in SQLite
  - `ts -l` shows `Wait` state and `Run at ...` output for scheduled jobs
  - `ts -i` shows `Schedule:` line with time and remaining duration
- **Client auto-reconnect on crash**: queued and running jobs survive server restart
  - Client reconnects every 5s using RECONNECT protocol
  - `s_add_job()` preserves QUEUED/RUNNING state (no fork, no DELINK)

### Changed
- Server `select()` uses 1s timeout for periodic schedule checks
- List display hides `(-nan%)` for jobs with zero runtime
- `ts -i` hides work/pause/elapsed time when value is zero

## [v2.3] — 2025-Q1

### Added
- **`--on-finish` per-job callback**: run a command after job finishes with full job info via placeholders
  - Placeholders: `{jobid}`, `{output}`, `{exitcode}`, `{pid}`, `{label}`, `{command}`, `{realtime}`, `{usertime}`, `{systime}`, `{pausetime}`, `{start_time}`, `{enque_time}`, `{end_time}`, `{slots}`
  - `{output}`, `{label}`, `{command}` auto-quoted for shell safety
  - `ENDJOB_OK` protocol: server sends final timing data (pause duration, start/enqueue/end time) after job finishes
  - Client-side execution (user context, not root)
- **Client auto-reconnect**: on server crash, client retries connection automatically
  - `RECONNECT`/`RECONNECT_OK` protocol for seamless re-attachment
  - First retry immediately, then every 60s
  - Works for both running and finished jobs
- **Orphan child cleanup**: server kills orphaned subprocesses when client disconnects during RUNNING/PAUSE state

### Removed
- **Server-side `--relink` mechanism**: replaced by client auto-reconnect
  - Removed `RELINK` state, `s_check_relink()`, `run_relink()`, `ptrace_pid()`, `wait_for_pid()`
- **Sound notification**: removed `SOUND` ifdef, `paplay`/PulseAudio defaults

### Changed
- Time calculation moved before job callbacks to provide timing data to `--on-finish`

## [v2.2] — 2024-Q2 (cpu-only branch)

### Added
- **Cgroups v2 support**: unified hierarchy (`cpu.max` + `cgroup.freeze`), compile-time switch (`make CGROUP_V2=1`)
- **User management via `vec_t`**: `struct User` with dynamic array, username-only config (UID resolved by `getpwnam`)
- **PID lookup**: `--find-by-pid` finds which job owns a process (including descendants via `/proc/*/children`)
- **Per-job boot time**: stores boot epoch per-job in SQLite `end_time_ms` column for correct wall-clock display after reboot
- **`REMOVEJOB_NOK` protocol**: proper error response when remove-job fails
- **Refresh safety**: `ts -X` only allows adding users, rejects removals or slot changes
- **Single-instance guard**: `/proc` scan on `--daemon` prevents two root servers
- **SQLite WAL mode**: `PRAGMA journal_mode=WAL` + `busy_timeout=5000`, checkpoint on graceful exit
- **Tools**: `tools/clear_finished.py` (clear/drop Finished table), `tools/migrate_uid.py` (migrate ts_UID to Linux UID)
- **man page**: `ts.1` manual page
- **Test script**: `manual_test.sh` covering all operations with `sleep` commands

### Changed
- **User config format**: `UID name slots` → `name slots` (no manual UID needed)
- **`struct Job.ts_UID`** → `struct User *user` pointer
- **All server functions** take `struct User *` instead of `int ts_UID`
- **`sprintf` → `snprintf`** in sqlite.c global buffer
- **`user_locker`**: `int` index → `struct User *` pointer
- **Cgroups refactor**: shared public interface dispatches to v1 or v2 internally

### Fixed
- PAUSE job `-r`/`-k`: thaw before cleanup/kill so signals can be delivered
- `cgroups_v1_cleanup_cpu`: EBUSY retry + thaw-before-kill ordering
- `new_finished_job`: use `insert_or_replace_DB` to avoid UNIQUE constraint on duplicate finish
- `read_DB`: recover user from `/proc/<pid>/status` for active Jobs table rows
- `read_jobid_DB`/`read_DB`: removed redundant `sqlite3_exec` before `sqlite3_prepare`

## [v1.3.1-cpu] — 2022-06-09

- readme updates
- bumped version
- erroneous free fix
- removed redundancy
- plain list output
- various memory fixes
- local installation support

## [v1.3.0-cpu] — 2021-11-18

- free malloc'ed memory
- more time units in `-i` display
- fixed Makefile
- git version embedding
- setenv/getenv/unsetenv support
- configurable log filename and directory
- changed gzip flag from `-g` to `-z`

## [v1.2.1-cpu] — 2021-10-07

- adaptive command display width
- more responsive command display
- updated readme and man page

## [v1.2-cpu] — 2021-05-28

- killed servers without terminating jobs
- auto-changelog script

## [v1.1.4-cpu] — 2021-02-08

- handled invalid dependencies
- fixed memory leaks

## [v1.1.3-cpu] — 2021-02-06

- multiple dependency support
- cmake support
- improved help

## [v1.1.2-cpu] — 2021-02-04

- dependency exit code check (`-W`)
- updated readme

## [v1.1.1-cpu] — 2020-12-05

- major bug fixes
- show full command
- shortened label/command display
- uninstall script
- various reformats

## v1.1.0-cpu — 2020-12-05

- kill all running
- dependency fix
- improved argument parsing
- fixed time unit
- get last queued job ID
- count running jobs
- initial release (forked from upstream task-spooler)
