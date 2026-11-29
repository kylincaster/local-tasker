# AGENTS.md

Agent guidance for this repository lives in [CLAUDE.md](CLAUDE.md). Read it first —
it covers the architecture, job lifecycle, scheduling internals, and conventions.

This file only records environment facts that differ per machine.

## Current build / runtime variant

**The deployed build is cgroups v1 — not v2.**

| Item | Value |
|---|---|
| Build command | `make` (plain, no `CGROUP_V2`) |
| cgroups backend | **v1** (`/sys/fs/cgroup/{cpu,freezer}`) |
| CPU binding (`LT_CPU_BIND`) | **disabled** |
| Client binary | `./localtasker`, version 2.8.0 |
| Server binary | `./localtaskerhub`, version 2.8.0 |
| Protocol version | **733** (`msg.h`) — client and server must be the same build |
| Default socket | `/tmp/socket-lt.root` (server runs as root) |
| Diagnostic log | `$LT_SOCKET.error` — server-only, single-line warnings, 32 MB rotation |

Protocol 733 added a trailing payload to `RUNJOB` (`--setenv` variables) and a
`failed` flag to `ANSWER_STATE`. An older client will desync on `RUNJOB`, so the
version check rejects it instead of tolerating it — always replace client and
server together.

`-N <num>` must be >= 1 and is rejected by the **client** before it contacts the
server. `normalize_num_slots()` in `jobs.c` stays only as a server-side guard
for stale or foreign clients.

Do **not** assume cgroups v2 paths (`cpu.max`, `cgroup.freeze`,
`cgroup.subtree_control`) exist on this host. `/sys/fs/cgroup/cgroup.controllers`
is absent; v1 controllers are mounted individually.

## Build variants (all must keep compiling)

```bash
make                                        # cgroups v1  <- deployed
make CGROUP_V2=1                            # cgroups v2
make CGROUP_V2=1 LT_CPU_BIND=1              # v2 + CPU binding
```

`make clean` runs `killall localtaskerhub` — avoid it while a server is running.
To rebuild without disturbing a live server:

```bash
mkdir -p /tmp/lt
make SERVER=/tmp/lt/localtaskerhub && mv /tmp/lt/localtaskerhub ./localtaskerhub
make CLIENT=/tmp/lt/localtasker     && mv /tmp/lt/localtasker     ./localtasker
```

## Testing

`testbench.sh` and `manual_test.sh` exercise the binaries end-to-end. There is no
unit-test framework; ad-hoc harnesses link the real `.o` files from `/tmp`.

Starting a server as a non-root user is refused by design, and cgroup setup
requires writable controllers, so functional tests need root or a user namespace
with a tmpfs mounted over `/sys/fs/cgroup`.

## Known caveats in this tree

- `cgroups.o` has no CFLAGS dependency in the `Makefile`, so switching between
  v1 and v2 builds (or toggling `LT_CPU_BIND`) in the same directory reuses a
  stale object. Remove `*.o` (not `make clean`) when switching variants.
- `CLAUDE.md` still documents a few behaviours that were fixed recently
  (dependency readiness, wall-time enforcement, `-N 0` normalisation).
