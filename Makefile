
PREFIX?=/usr/local
PREFIX_LOCAL=~
GLIBCFLAGS=#-D_XOPEN_SOURCE=500 -D__STRICT_ANSI__
CPPFLAGS+=$(GLIBCFLAGS) -D_DEFAULT_SOURCE
CFLAGS?=-pedantic -ansi -Wall -g -std=gnu11 -fcommon -Wno-format-truncation # -DSOUND
ifdef CGROUP_V2
CFLAGS += -DCGROUP_V2
endif
ifdef LT_CPU_BIND
CFLAGS += -DLT_CPU_BIND
LDFLAGS += -lpthread
endif

COMMON_OBJS = sockpath.o \
	msg.o \
	msgdump.o \
	error.o \
	utils.o \
	runtime_limit.o \
	signals.o

CLIENT_OBJS = client_main.o \
	client.o \
	client_stubs.o \
	execute.o \
	tail.o \
	env.o

SERVER_OBJS = main.o \
	server.o \
	server_start.o \
	jobs.o \
	notify.o \
	job_ops.o \
	server_user.o \
	server_env.o \
	list.o \
	print.o \
	info.o \
	user.o \
	cJSON.o \
	sqlite.o \
	cgroups.o \
	vec.o
ifdef LT_CPU_BIND
SERVER_OBJS += cpu_bind.o
endif

CLIENT = localtasker
SERVER = localtaskerhub
INSTALL=install -c

GIT_REPO=$(shell git rev-parse --is-inside-work-tree)

all: $(CLIENT) $(SERVER)

$(CLIENT): $(COMMON_OBJS) $(CLIENT_OBJS)
	$(CC) $(LDFLAGS) -o $(CLIENT) $(COMMON_OBJS) $(CLIENT_OBJS)

$(SERVER): $(COMMON_OBJS) $(SERVER_OBJS)
	$(CC) $(LDFLAGS) -o $(SERVER) $(COMMON_OBJS) $(SERVER_OBJS) -lsqlite3

%.o : %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

# ---------- 依赖 ----------
main.o: main.c main.h version.h defaults.h server_start.h signals.h error.h
ifeq ($(GIT_REPO), true)
	GIT_VERSION=$$(echo $$(git describe --dirty --always --tags) | tr - +); \
	$(CC) $(CFLAGS) $(CPPFLAGS) -DLT_VERSION=$$GIT_VERSION -c $< -o $@
endif

client_main.o: client_main.c main.h version.h defaults.h client.h msg.h user.h utils.h runtime_limit.h error.h sockpath.h server.h signals.h
ifeq ($(GIT_REPO), true)
	GIT_VERSION=$$(echo $$(git describe --dirty --always --tags) | tr - +); \
	$(CC) $(CFLAGS) $(CPPFLAGS) -DLT_VERSION=$$GIT_VERSION -c $< -o $@
endif

client_stubs.o: client_stubs.c main.h msg.h jobs.h server.h notify.h sqlite.h
sockpath.o: sockpath.c sockpath.h main.h
user.o: user.c user.h main.h defaults.h jobs.h
server.o: server.c server.h main.h msg.h jobs.h user.h vec.h defaults.h error.h notify.h job_ops.h server_user.h server_env.h server_start.h sqlite.h cgroups.h signals.h runtime_limit.h info.h print.h
server_start.o: server_start.c server_start.h sockpath.h server.h main.h error.h user.h runtime_limit.h sqlite.h version.h cpu_bind.h
client.o: client.c client.h main.h msg.h sockpath.h error.h utils.h env.h execute.h tail.h runtime_limit.h
msgdump.o: msgdump.c msgdump.h main.h msg.h
jobs.o: jobs.c jobs.h server.h main.h msg.h user.h defaults.h sqlite.h runtime_limit.h cgroups.h info.h list.h utils.h notify.h error.h server_env.h cjson/cJSON.h cpu_bind.h
notify.o: notify.c notify.h jobs.h main.h msg.h vec.h error.h
job_ops.o: job_ops.c job_ops.h main.h msg.h jobs.h user.h vec.h list.h info.h print.h runtime_limit.h error.h server_user.h utils.h cjson/cJSON.h cpu_bind.h
server_user.o: server_user.c server_user.h main.h msg.h jobs.h user.h vec.h runtime_limit.h sqlite.h utils.h list.h cgroups.h
server_env.o: server_env.c server_env.h main.h msg.h jobs.h error.h
execute.o: execute.c execute.h main.h msg.h jobs.h signals.h error.h client.h runtime_limit.h
msg.o: msg.c msg.h main.h jobs.h defaults.h msgdump.h error.h
error.o: error.c error.h main.h msg.h server.h sockpath.h sqlite.h notify.h msgdump.h jobs.h version.h
signals.o: signals.c signals.h main.h msg.h
list.o: list.c list.h jobs.h main.h msg.h user.h runtime_limit.h cgroups.h error.h
print.o: print.c print.h main.h msg.h error.h
info.o: info.c info.h jobs.h main.h msg.h error.h runtime_limit.h
env.o: env.c env.h main.h msg.h error.h signals.h
tail.o: tail.c tail.h main.h msg.h error.h client.h
cJSON.o : cjson/cJSON.c cjson/cJSON.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
sqlite.o: sqlite.c sqlite.h defaults.h main.h msg.h jobs.h utils.h error.h user.h
runtime_limit.o: runtime_limit.c runtime_limit.h main.h msg.h jobs.h defaults.h error.h utils.h
cpu_bind.o: cpu_bind.c cpu_bind.h topology.h vec.h
cgroups.o: cgroups.c cgroups.h main.h msg.h jobs.h error.h list.h user.h cpu_bind.h
vec.o: vec.c vec.h
utils.o: utils.c utils.h error.h

clean:
	rm -f *.o $(CLIENT) $(SERVER)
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
