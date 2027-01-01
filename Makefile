
PREFIX?=/usr/local
PREFIX_LOCAL=~
GLIBCFLAGS=#-D_XOPEN_SOURCE=500 -D__STRICT_ANSI__
CPPFLAGS+=$(GLIBCFLAGS) -D_DEFAULT_SOURCE

# ---------- defaults confirmed by make.py ----------
# `./make.py` detects the host and writes build-config.mk, which supplies the
# default build mode (DEBUG / CGROUP_V2 / LT_CPU_BIND / PID_CLEANER / GPU). This Makefile never runs
# detection itself, so `make` stays fast and reproducible.
#
# `-include` (not `include`): a plain `make` works on a fresh checkout where the
# file has never been generated.
#
# The fallbacks below apply whether or not build-config.mk exists, and every
# value can still be overridden on the command line -- `make DEBUG=1` wins over
# anything recorded in the file.
-include build-config.mk
DEBUG      ?= 0
CGROUP_V2  ?= 0
LT_CPU_BIND ?= 0
# GPU support: disabled by default. ./make.py enables it automatically when an
# NVIDIA GPU is detected and records the choice in build-config.mk;
# `make GPU=1` / `make GPU=0` override it directly.
GPU        ?= 0
# MPI PID Cleaner: disabled by default. ./make.py asks whether to enable it
# (default no) and records the choice in build-config.mk; `make PID_CLEANER=1`
# enables it directly, `PID_CLEANER=0` (or ENABLE_PID_CLEANER=0) compiles it
# out completely.
PID_CLEANER ?= 0
ENABLE_PID_CLEANER ?= $(PID_CLEANER)

# Boolean switches, normalised. `ifdef` only asks whether a variable has a
# non-empty value, so `make DEBUG=0` used to enable a debug build and
# `make CGROUP_V2=0` used to compile the v2 backend. Compare the value instead:
#   true/1/yes/on  -> enabled;  false/0/no/off/<empty> -> disabled
LT_TRUE := true 1 yes on

ifneq ($(filter $(DEBUG),$(LT_TRUE)),)
LT_USE_DEBUG := 1
else
LT_USE_DEBUG := 0
endif

ifneq ($(filter $(CGROUP_V2),$(LT_TRUE)),)
LT_USE_CGV2 := 1
else
LT_USE_CGV2 := 0
endif

ifneq ($(filter $(LT_CPU_BIND),$(LT_TRUE)),)
LT_USE_BIND := 1
else
LT_USE_BIND := 0
endif

ifneq ($(filter $(ENABLE_PID_CLEANER),$(LT_TRUE)),)
LT_USE_PID_CLEANER := 1
else
LT_USE_PID_CLEANER := 0
endif

ifneq ($(filter $(GPU),$(LT_TRUE)),)
LT_USE_GPU := 1
else
LT_USE_GPU := 0
endif

# Version string compiled into every object, so `local-tasker -V`, the hub
# banner (main.c/server_start.c) and the diagnostic-log banner (error.c) all
# report the same `git describe` string. Empty outside a git checkout ->
# version.h fallback applies.
GIT_VERSION := $(shell git describe --tags --dirty --always 2>/dev/null | tr - +)
ifneq ($(strip $(GIT_VERSION)),)
CPPFLAGS += -DLT_VERSION=$(GIT_VERSION)
endif

CFLAGS?=-pedantic -ansi -Wall -g -std=gnu11 -fcommon -Wno-format-truncation # -DSOUND
ifeq ($(LT_USE_CGV2),1)
CFLAGS += -DCGROUP_V2
endif
ifeq ($(LT_USE_BIND),1)
CFLAGS += -DLT_CPU_BIND
LDFLAGS += -lpthread
endif
ifeq ($(LT_USE_PID_CLEANER),1)
CFLAGS += -DENABLE_PID_CLEANER
LDFLAGS += -lpthread
endif
ifeq ($(LT_USE_GPU),1)
CFLAGS += -DLT_GPU
LDFLAGS += -lpthread
endif

# ---------- per-variant object directory ----------
# Every variant gets its own object directory, so switching between v1/v2 and
# CPU-binding builds never reuses objects compiled with different defines.
OBJDIR := obj
ifeq ($(LT_USE_CGV2),1)
OBJDIR := $(OBJDIR)-v2
endif
ifeq ($(LT_USE_BIND),1)
OBJDIR := $(OBJDIR)-bind
endif
ifeq ($(LT_USE_GPU),1)
OBJDIR := $(OBJDIR)-gpu
endif
ifeq ($(LT_USE_DEBUG),1)
OBJDIR := $(OBJDIR)-debug
endif
# Keep objects for the enabled PID Cleaner variant separate: the default stays
# the historical obj/ naming, while PID_CLEANER=1 gets its own directory so a
# toggle can never reuse objects built with or without the macro.
ifeq ($(LT_USE_PID_CLEANER),1)
OBJDIR := $(OBJDIR)-pidclean
endif

# ---------- build variant, baked into the binaries ----------
# The binaries are NOT per-variant: `make CGROUP_V2=1` overwrites the same
# ./local-taskerhub that a plain `make` produced. `make clean` does not help --
# the variant is decided by the make command line, not by leftover objects.
# Baking the variant into every binary is what makes a stale/wrong-variant
# build detectable: `local-tasker -V`, the hub banner and the diagnostic-log
# "server start" line all report it.
CG_VARIANT := v1
ifeq ($(LT_USE_CGV2),1)
CG_VARIANT := v2
endif
BIND_VARIANT := off
ifeq ($(LT_USE_BIND),1)
BIND_VARIANT := on
endif
GPU_VARIANT := off
ifeq ($(LT_USE_GPU),1)
GPU_VARIANT := on
endif
# DEBUG builds a non-root test channel for automated (AI) testing: no cgroup
# usage, no root requirement, separate binaries/socket/DB so it can never
# collide with or disturb a production install. Never use for deployment.
DEBUG_VARIANT := release
ifeq ($(LT_USE_DEBUG),1)
DEBUG_VARIANT := debug
endif
CPPFLAGS += -DLT_CG_VARIANT=$(CG_VARIANT) -DLT_BIND_VARIANT=$(BIND_VARIANT) -DLT_GPU_VARIANT=$(GPU_VARIANT)
ifeq ($(LT_USE_DEBUG),1)
CPPFLAGS += -DLT_DEBUG_BUILD=1
endif

# One-line summary printed at the end of every build, so the terminal that ran
# `make` records which variant it just produced.
VARIANT_SUMMARY = cgroups $(CG_VARIANT), cpu-bind $(BIND_VARIANT), gpu $(GPU_VARIANT), $(DEBUG_VARIANT) build, objects in $(OBJDIR)/

# All C sources live in src/, so the pattern rule needs a search path. Object
# names stay flat ($(OBJDIR)/jobs.o) -- only one file per basename exists.
SRCDIR := src
vpath %.c $(SRCDIR)
vpath %.h $(SRCDIR)

# Headers are included by bare name ("jobs.h"), so src/ must be on the include
# path. It is -I rather than -iquote because cJSON is vendored under src/cjson/
# and included as "cjson/cJSON.h" from there.
CPPFLAGS += -I$(SRCDIR)

# The repo root is also on the include path, and only for topology.h: it is
# generated there by ./make.py, but src/cpu_bind.h includes it as "topology.h".
# A quoted include is resolved relative to the *including* file, so after the C
# sources moved into src/ that lookup started in src/ and every CPU-binding
# build failed with "topology.h: No such file or directory".
CPPFLAGS += -I.

COMMON_OBJS = $(OBJDIR)/sockpath.o \
	$(OBJDIR)/msg.o \
	$(OBJDIR)/worktree.o \
	$(OBJDIR)/msgdump.o \
	$(OBJDIR)/error.o \
	$(OBJDIR)/utils.o \
	$(OBJDIR)/runtime_limit.o \
	$(OBJDIR)/config.o \
	$(OBJDIR)/signals.o

CLIENT_OBJS = $(OBJDIR)/client_main.o \
	$(OBJDIR)/client.o \
	$(OBJDIR)/client_stubs.o \
	$(OBJDIR)/execute.o \
	$(OBJDIR)/tail.o \
	$(OBJDIR)/env.o

SERVER_OBJS = $(OBJDIR)/main.o \
	$(OBJDIR)/server.o \
	$(OBJDIR)/server_start.o \
	$(OBJDIR)/jobs.o \
	$(OBJDIR)/notify.o \
	$(OBJDIR)/job_ops.o \
	$(OBJDIR)/server_user.o \
	$(OBJDIR)/server_env.o \
	$(OBJDIR)/list.o \
	$(OBJDIR)/print.o \
	$(OBJDIR)/info.o \
	$(OBJDIR)/user.o \
	$(OBJDIR)/cJSON.o \
	$(OBJDIR)/sqlite.o \
	$(OBJDIR)/cgroups.o \
	$(OBJDIR)/resource.o \
	$(OBJDIR)/vec.o
ifeq ($(LT_USE_BIND),1)
SERVER_OBJS += $(OBJDIR)/cpu_bind.o
endif
ifeq ($(LT_USE_PID_CLEANER),1)
SERVER_OBJS += $(OBJDIR)/pidclean.o
endif
ifeq ($(LT_USE_GPU),1)
SERVER_OBJS += $(OBJDIR)/gpu.o $(OBJDIR)/gpu_nvidia.o \
	$(OBJDIR)/gpu_monitor.o $(OBJDIR)/gpu_db.o $(OBJDIR)/gpu_cgroups.o
endif

CLIENT = local-tasker
SERVER = local-taskerhub
# A debug build gets its own binaries so a `make DEBUG=1` can never overwrite
# the production ./local-tasker / ./local-taskerhub an admin installed. This is
# the one place where variant separation is mandatory rather than cosmetic:
# the debug variant is a different program (no cgroups, no root, own socket).
ifeq ($(LT_USE_DEBUG),1)
CLIENT = local-tasker-debug
SERVER = local-taskerhub-debug
endif
INSTALL=install -c

# The binaries are not per-variant (except DEBUG), so their mtime alone cannot
# prove which variant produced them. Each link drops a marker inside its object
# directory and removes the other variants' markers; a variant switch therefore
# always re-links instead of silently keeping a binary built with other defines.
#
# Collected by wildcard rather than listed: the combinations are obj, obj-v2,
# obj-bind, obj-v2-bind and each with -debug, and a hand-written list missed
# obj-*-debug, which let a stale debug binary survive a variant switch.
VARIANT_MARKERS = $(wildcard obj*/.linked)

all: $(CLIENT) $(SERVER)
	@echo "  built: $(CLIENT) $(SERVER)  [$(VARIANT_SUMMARY)]"

$(CLIENT): $(COMMON_OBJS) $(CLIENT_OBJS) $(OBJDIR)/.linked
	$(CC) $(LDFLAGS) -o $(CLIENT) $(COMMON_OBJS) $(CLIENT_OBJS)
	@rm -f $(filter-out $(OBJDIR)/.linked,$(VARIANT_MARKERS))

$(SERVER): $(COMMON_OBJS) $(SERVER_OBJS) $(OBJDIR)/.linked
	$(CC) $(LDFLAGS) -o $(SERVER) $(COMMON_OBJS) $(SERVER_OBJS) -lsqlite3
	@rm -f $(filter-out $(OBJDIR)/.linked,$(VARIANT_MARKERS))

# CPU binding compiles `#include "topology.h"` (src/cpu_bind.h). That header is
# generated by gen_topology.py, which ./make.py runs when a binding
# mode is confirmed -- but `make LT_CPU_BIND=1` on a fresh checkout, or after
# `make clean` removed nothing but someone deleted the header, would otherwise
# fail with a bare "topology.h: No such file or directory" pointing at the wrong
# place. The rule below turns that into one actionable line.
#
# It is defined only for binding builds: on a non-binding build nothing includes
# topology.h, and a broken generator must not be able to block an ordinary
# build. The header is a prerequisite rather than something the Makefile
# generates, because the Makefile never probes the host (see the top of this
# file): hwloc and the strategy choice belong to make.py.
ifeq ($(LT_USE_BIND),1)
$(COMMON_OBJS) $(CLIENT_OBJS) $(SERVER_OBJS) $(OBJDIR)/cJSON.o: topology.h
topology.h:
	@echo "  error: topology.h is missing; CPU binding needs it." >&2
	@echo "         Run ./make.py and confirm a CPU-binding mode (it writes" >&2
	@echo "         topology.h), or generate it directly with" >&2
	@echo "           python3 gen_topology.py --output topology.h" >&2
	@exit 1
endif

$(OBJDIR):
	mkdir -p $@

$(OBJDIR)/.linked: | $(OBJDIR)
	@touch $@

$(OBJDIR)/%.o : %.c | $(OBJDIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -MMD -MP -c $< -o $@

# cJSON is vendored in a subdirectory, so vpath cannot locate it.
$(OBJDIR)/cJSON.o : $(SRCDIR)/cjson/cJSON.c | $(OBJDIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -rf obj obj-* \
		local-tasker local-taskerhub local-tasker-debug local-taskerhub-debug
	-killall local-taskerhub

install: all
	$(INSTALL) -d $(PREFIX)/bin
	$(INSTALL) local-tasker $(PREFIX)/bin
	$(INSTALL) local-taskerhub $(PREFIX)/bin
	$(INSTALL) -d $(PREFIX)/share/man/man1
	$(INSTALL) -m 644 local-tasker.1 $(PREFIX)/share/man/man1

install-local: all
	$(INSTALL) -d $(PREFIX_LOCAL)/bin
	$(INSTALL) local-tasker $(PREFIX_LOCAL)/bin
	$(INSTALL) local-taskerhub $(PREFIX_LOCAL)/bin
	$(INSTALL) -d $(PREFIX_LOCAL)/.local/share/man/man1
	$(INSTALL) -m 644 local-tasker.1 $(PREFIX_LOCAL)/.local/share/man/man1

mpi_pi: tools/mpi_pi.c
	mpicc -O2 -fopenmp -o tools/mpi_pi tools/mpi_pi.c

.PHONY: uninstall
uninstall:
	rm -f $(PREFIX)/bin/local-tasker $(PREFIX)/bin/local-taskerhub
	rm -f $(PREFIX)/share/man/man1/local-tasker.1

uninstall-local:
	rm -f $(PREFIX_LOCAL)/bin/local-tasker $(PREFIX_LOCAL)/bin/local-taskerhub
	rm -f $(PREFIX_LOCAL)/.local/share/man/man1/local-tasker.1

# Auto-generated header dependencies (-MMD -MP); absent on a fresh tree.
-include $(OBJDIR)/*.d
