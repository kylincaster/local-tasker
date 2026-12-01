
PREFIX?=/usr/local
PREFIX_LOCAL=~
GLIBCFLAGS=#-D_XOPEN_SOURCE=500 -D__STRICT_ANSI__
CPPFLAGS+=$(GLIBCFLAGS) -D_DEFAULT_SOURCE

# Version string compiled into every object, so `localtasker -V`, the hub
# banner (main.c/server_start.c) and the diagnostic-log banner (error.c) all
# report the same `git describe` string. Empty outside a git checkout ->
# version.h fallback applies.
GIT_VERSION := $(shell git describe --tags --dirty --always 2>/dev/null | tr - +)
ifneq ($(strip $(GIT_VERSION)),)
CPPFLAGS += -DLT_VERSION=$(GIT_VERSION)
endif

CFLAGS?=-pedantic -ansi -Wall -g -std=gnu11 -fcommon -Wno-format-truncation # -DSOUND
ifdef CGROUP_V2
CFLAGS += -DCGROUP_V2
endif
ifdef LT_CPU_BIND
CFLAGS += -DLT_CPU_BIND
LDFLAGS += -lpthread
endif

# ---------- per-variant object directory ----------
# Every variant gets its own object directory, so switching between v1/v2 and
# CPU-binding builds never reuses objects compiled with different defines.
OBJDIR := obj
ifdef CGROUP_V2
OBJDIR := $(OBJDIR)-v2
endif
ifdef LT_CPU_BIND
OBJDIR := $(OBJDIR)-bind
endif

COMMON_OBJS = $(OBJDIR)/sockpath.o \
	$(OBJDIR)/msg.o \
	$(OBJDIR)/msgdump.o \
	$(OBJDIR)/error.o \
	$(OBJDIR)/utils.o \
	$(OBJDIR)/runtime_limit.o \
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
	$(OBJDIR)/vec.o
ifdef LT_CPU_BIND
SERVER_OBJS += $(OBJDIR)/cpu_bind.o
endif

CLIENT = localtasker
SERVER = localtaskerhub
INSTALL=install -c

# The binaries are not per-variant, so their mtime alone cannot prove which
# variant produced them. Each link drops a marker inside its object directory
# and removes the other variants' markers; a variant switch therefore always
# re-links instead of silently keeping a binary built with other defines.
VARIANT_MARKERS = obj/.linked obj-v2/.linked obj-bind/.linked obj-v2-bind/.linked

all: $(CLIENT) $(SERVER)

$(CLIENT): $(COMMON_OBJS) $(CLIENT_OBJS) $(OBJDIR)/.linked
	$(CC) $(LDFLAGS) -o $(CLIENT) $(COMMON_OBJS) $(CLIENT_OBJS)
	@rm -f $(filter-out $(OBJDIR)/.linked,$(VARIANT_MARKERS))

$(SERVER): $(COMMON_OBJS) $(SERVER_OBJS) $(OBJDIR)/.linked
	$(CC) $(LDFLAGS) -o $(SERVER) $(COMMON_OBJS) $(SERVER_OBJS) -lsqlite3
	@rm -f $(filter-out $(OBJDIR)/.linked,$(VARIANT_MARKERS))

$(OBJDIR):
	mkdir -p $@

$(OBJDIR)/.linked: | $(OBJDIR)
	@touch $@

$(OBJDIR)/%.o : %.c | $(OBJDIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -MMD -MP -c $< -o $@

# cJSON lives in a subdirectory, so the pattern rule above cannot match it.
$(OBJDIR)/cJSON.o : cjson/cJSON.c | $(OBJDIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -rf obj obj-v2 obj-bind obj-v2-bind $(CLIENT) $(SERVER)
	-killall localtaskerhub

install: all
	$(INSTALL) -d $(PREFIX)/bin
	$(INSTALL) localtasker $(PREFIX)/bin
	$(INSTALL) localtaskerhub $(PREFIX)/bin
	$(INSTALL) -d $(PREFIX)/share/man/man1
	$(INSTALL) -m 644 localtasker.1 $(PREFIX)/share/man/man1

install-local: all
	$(INSTALL) -d $(PREFIX_LOCAL)/bin
	$(INSTALL) localtasker $(PREFIX_LOCAL)/bin
	$(INSTALL) localtaskerhub $(PREFIX_LOCAL)/bin
	$(INSTALL) -d $(PREFIX_LOCAL)/.local/share/man/man1
	$(INSTALL) -m 644 localtasker.1 $(PREFIX_LOCAL)/.local/share/man/man1

mpi_pi: tools/mpi_pi.c
	mpicc -O2 -fopenmp -o tools/mpi_pi tools/mpi_pi.c

.PHONY: uninstall
uninstall:
	rm -f $(PREFIX)/bin/localtasker $(PREFIX)/bin/localtaskerhub
	rm -f $(PREFIX)/share/man/man1/localtasker.1

uninstall-local:
	rm -f $(PREFIX_LOCAL)/bin/localtasker $(PREFIX_LOCAL)/bin/localtaskerhub
	rm -f $(PREFIX_LOCAL)/.local/share/man/man1/localtasker.1

# Auto-generated header dependencies (-MMD -MP); absent on a fresh tree.
-include $(OBJDIR)/*.d
