#!/bin/bash
# Cgroups v2 selftest on a fake cgroup filesystem.
#
# The deployed root server keeps the real /sys/fs/cgroup busy and needs root,
# so this test never touches it. It compiles the real src/cgroups.c with
# CGROUP_V2=1 and a compile-time LT_CGROUP_ROOT pointing at a temporary
# directory, then emulates the files the kernel would auto-create on mkdir()
# through a small link-time wrapper. That exercises the v2 code paths without
# root and without modifying /sys:
#
#   1. controller detection / subtree_control enabling
#   2. CPU quota (cpu.max) written before PID attachment (cpu.max + cgroup.procs)
#   3. CPU binding cpuset writes + shrink guard, and that the PID is attached
#      only by cgroups_v2_cpu() after cpu.max is set
#   4. freeze/thaw event handling
#   5. MPI PID Cleaner membership scan (LOCALTASKER_*/cgroup.procs)
#   6. restart CPU-binding recovery + stale cgroup cleanup
#
# This is an emulator: it proves the code writes/reads the v2 files in the
# expected order, not that the kernel enforces the quota/freezer.
#
#   ./tools/cgroups-v2-selftest.sh
#
# Exit status: 0 on pass, 1 on failure.

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 1

PASS=0
FAIL=0
ok()  { PASS=$((PASS+1)); printf '  ok    %s\n' "$1"; }
bad() { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
hdr() { printf '\n%s\n' "$1"; }

WORK=$(mktemp -d /tmp/opencode/lt-cgv2-XXXXXX)
FAKE="$WORK/cgroup"
INC="$WORK/include"
trap 'rm -rf "$WORK"' EXIT INT TERM

mkdir -p "$FAKE" "$INC"

# Minimal topology header for the LT_CPU_BIND code paths (cgroups.c only
# needs the constants, not the generated CPU layout).
cat > "$INC/topology.h" <<'EOF'
#ifndef TOPOLOGY_H
#define TOPOLOGY_H
#define NUM_NODES            2
#define NUM_GROUPS           2
#define MAX_CORES_PER_GROUP  4
#define MAX_OS_CPU           8
#define MAX_GROUPS_PER_NODE  1
#define TOPOLOGY_INIT {0}
#endif
EOF

# Fake kernel files that appear synchronously in a new cgroup directory.
: > "$FAKE/cgroup.controllers"
printf 'cpu cpuset memory\n' > "$FAKE/cgroup.controllers"
: > "$FAKE/cgroup.subtree_control"
: > "$FAKE/cgroup.procs"

cat > "$WORK/harness.c" <<'EOF'
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "main.h"
#include "cgroups.h"
#include "error.h"
#include "jobs.h"
#include "list.h"
#include "user.h"
#include "cpu_bind.h"

#ifndef LT_CGROUP_ROOT
#error "LT_CGROUP_ROOT must be defined by the test build"
#endif

vec_t active_jobs;

static int failures;
static const char *fake_root = LT_CGROUP_ROOT;

static void fail(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("  FAIL  ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    failures++;
}

static void pass(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("  ok    ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

/* ---- fake cgroup kernel emulation via --wrap=mkdir/rmdir ---- */

static void touch_file(const char *dir, const char *name, const char *initial) {
    char path[1024];
    FILE *fp;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fp = fopen(path, "w");
    if (!fp) return;
    if (initial != NULL) fputs(initial, fp);
    fclose(fp);
}

static void emulate_cgroup_files(const char *dir) {
    touch_file(dir, "cgroup.procs", "");
    touch_file(dir, "cpu.max", "max 100000\n");
    touch_file(dir, "cpu.stat", "usage_usec 0\nuser_usec 0\nsystem_usec 0\n");
    touch_file(dir, "memory.stat", "anon 0\n");
    touch_file(dir, "memory.current", "0\n");
    touch_file(dir, "cgroup.events", "frozen 0\n");
    touch_file(dir, "cgroup.freeze", "0\n");
    /* cpuset.cpus and cpuset.mems exist because the parent enabled +cpuset */
    touch_file(dir, "cpuset.cpus", "");
    touch_file(dir, "cpuset.mems", "");
}

extern int __real_mkdir(const char *pathname, mode_t mode);
int __wrap_mkdir(const char *pathname, mode_t mode) {
    int rc = __real_mkdir(pathname, mode);
    if (rc == 0 && strstr(pathname, "LOCALTASKER_") != NULL)
        emulate_cgroup_files(pathname);
    return rc;
}

extern int __real_rmdir(const char *pathname);
int __wrap_rmdir(const char *pathname) {
    if (strstr(pathname, "LOCALTASKER_") != NULL) {
        static const char *files[] = {
            "cgroup.procs", "cpu.max", "cpu.stat", "memory.stat",
            "memory.current", "cgroup.events", "cgroup.freeze",
            "cpuset.cpus", "cpuset.mems"
        };
        char p[1024];
        for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
            snprintf(p, sizeof(p), "%s/%s", pathname, files[i]);
            unlink(p);
        }
    }
    return __real_rmdir(pathname);
}

/* ---- stubs required by cgroups.c ---- */

void error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "error: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(2);
}

void warning(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "warning: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

int s_check_running_pid(pid_t pid) {
    if (pid <= 0) return 0;
    return kill(pid, 0) == 0 || errno == EPERM;
}

static struct Job *fake_job;
struct Job *findjob(int jobid) {
    if (fake_job != NULL && fake_job->jobid == jobid)
        return fake_job;
    return NULL;
}

int is_sleep(const struct Job *p) { (void)p; return 0; }
void kill_pids(int parent_pid, int signal, const char *cmd) {
    (void)parent_pid; (void)signal; (void)cmd;
}
void cgroup_io_wait_if_busy(void) {}

static void make_alloc_strs(char **cpus, char **mems) {
    if (cpus) *cpus = strdup("0-3");
    if (mems) *mems = strdup("0");
}

char *cpu_bind_format_cpus(const struct CpuAlloc *a) {
    (void)a;
    char *s = NULL;
    make_alloc_strs(&s, NULL);
    return s;
}

char *cpu_bind_format_mems(const struct CpuAlloc *a) {
    (void)a;
    char *s = NULL;
    make_alloc_strs(NULL, &s);
    return s;
}

int cpu_bind_parse_cpuset(const char *str, int *cpus, int max_cpus) {
    if (!str || !*str || max_cpus <= 0) return -1;
    if (strcmp(str, "0-3") == 0 && max_cpus >= 4) {
        for (int i = 0; i < 4; i++) cpus[i] = i;
        return 4;
    }
    /* single CPU only for this test */
    int v = atoi(str);
    if (v < 0 || v >= INT_MAX) return -1;
    cpus[0] = v;
    return 1;
}

static struct CpuAlloc *claimed_alloc;
static int claimed_jobid;
struct CpuAlloc *cpu_bind_claim(int jobid, const int *cpus, int count,
                                int mem_nodes, int primary_node) {
    struct CpuAlloc *a = calloc(1, sizeof(*a) +
                                (size_t)(count > 0 ? count : 1) * sizeof(int));
    if (!a) return NULL;
    a->jobid = jobid;
    a->count = count;
    a->slots = count;
    a->mem_nodes = mem_nodes;
    a->primary_node = primary_node;
    for (int i = 0; i < count; i++) a->os_cpus[i] = cpus[i];
    claimed_jobid = jobid;
    claimed_alloc = a;
    return a;
}

/* ---- small test helpers ---- */

static int read_all(const char *rel, char *buf, size_t size) {
    char path[1024];
    FILE *fp;
    size_t n;
    snprintf(path, sizeof(path), "%s/%s", fake_root, rel);
    fp = fopen(path, "r");
    if (!fp) return -1;
    n = fread(buf, 1, size - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
    return 0;
}

static void write_rel(const char *rel, const char *content) {
    char path[1024];
    FILE *fp;
    snprintf(path, sizeof(path), "%s/%s", fake_root, rel);
    fp = fopen(path, "w");
    if (!fp) return;
    fputs(content, fp);
    fclose(fp);
}

static int expect_content(const char *what, const char *rel, const char *want) {
    char got[512];
    if (read_all(rel, got, sizeof(got)) != 0) {
        fail("%s: cannot read %s", what, rel);
        return 0;
    }
    if (strcmp(got, want) != 0) {
        fail("%s: %s is \"%s\", expected \"%s\"", what, rel, got, want);
        return 0;
    }
    pass("%s (%s = %s)", what, rel, want);
    return 1;
}

static int job_dir_exists(int jobid, pid_t pid) {
    char path[1024];
    struct stat st;
    snprintf(path, sizeof(path), "%s/LOCALTASKER_%d_%d",
             fake_root, jobid, (int)pid);
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int main(void) {
    char buf[512];

    /* 1. controller init / subtree_control */
    cgroups_v2_init();
    if (read_all("cgroup.subtree_control", buf, sizeof(buf)) == 0 &&
        strstr(buf, "cpu") != NULL && strstr(buf, "cpuset") != NULL)
        pass("v2 init enables cpu+cpuset in subtree_control");
    else
        fail("v2 init did not enable required controllers (got \"%s\")", buf);

    /* 2. CPU quota + PID attach */
    {
        struct Job j;
        memset(&j, 0, sizeof(j));
        j.jobid = 1001;
        j.pid = 4000000; /* not a live pid; emulator only writes the file */
        j.num_slots = 4;
        cgroups_create_job(&j);
        if (job_dir_exists(1001, 4000000))
            pass("v2 CPU job cgroup created");
        else
            fail("v2 CPU job cgroup missing");
        expect_content("v2 CPU quota is num_slots*period",
                       "LOCALTASKER_1001_4000000/cpu.max", "400000 100000");
        expect_content("v2 PID attached to unified cgroup",
                       "LOCALTASKER_1001_4000000/cgroup.procs", "4000000");
    }

    /* 3. CPU binding cpuset, ordering, shrink guard */
    {
        struct Job j;
        int w;
        memset(&j, 0, sizeof(j));
        j.jobid = 1002;
        j.pid = 4000001;
        j.num_slots = 2;

        /* initial cpuset before cgroups_create_job: must not attach PID yet,
         * otherwise execute.c would unblock before cpu.max exists */
        w = cgroups_set_cpuset_guarded(j.jobid, j.pid, "0-3", "0");
        if (w == 1)
            pass("v2 cpuset write accepted for new cgroup");
        else
            fail("v2 cpuset write rejected (%d)", w);
        expect_content("v2 cpuset.cpus written",
                       "LOCALTASKER_1002_4000001/cpuset.cpus", "0-3");
        expect_content("v2 cpuset.mems written",
                       "LOCALTASKER_1002_4000001/cpuset.mems", "0");
        expect_content("v2 binding does not attach PID before cpu.max",
                       "LOCALTASKER_1002_4000001/cgroup.procs", "");

        cgroups_create_job(&j);
        expect_content("v2 creator sets quota for bound job",
                       "LOCALTASKER_1002_4000001/cpu.max", "200000 100000");
        expect_content("v2 creator attaches PID last",
                       "LOCALTASKER_1002_4000001/cgroup.procs", "4000001");

        /* active cgroup shrink must be refused, enlargement allowed */
        w = cgroups_set_cpuset_guarded(j.jobid, j.pid, "0-1", "0");
        if (w == 0)
            pass("v2 cpuset shrink refused while task attached");
        else
            fail("v2 cpuset shrink was accepted (%d)", w);
        expect_content("v2 cpuset unchanged after refused shrink",
                       "LOCALTASKER_1002_4000001/cpuset.cpus", "0-3");

        w = cgroups_set_cpuset_guarded(j.jobid, j.pid, "0-7", "0");
        if (w == 1)
            pass("v2 cpuset enlargement accepted");
        else
            fail("v2 cpuset enlargement rejected (%d)", w);
        expect_content("v2 cpuset.cpus updated after enlarge",
                       "LOCALTASKER_1002_4000001/cpuset.cpus", "0-7");
    }

    /* 4. freeze / thaw */
    {
        struct Job j;
        memset(&j, 0, sizeof(j));
        j.jobid = 1002;
        j.pid = 4000001;
        j.num_slots = 2;

        write_rel("LOCALTASKER_1002_4000001/cgroup.events", "frozen 1\n");
        if (cgroups_is_frozen(&j) == 1)
            pass("v2 frozen state read from cgroup.events");
        else
            fail("v2 frozen state not detected");
        if (cgroups_freeze_job(&j) == 0)
            pass("v2 freeze writes cgroup.freeze=1 and waits on events");
        else
            fail("v2 freeze failed");
        expect_content("v2 cgroup.freeze set to 1 after freeze",
                       "LOCALTASKER_1002_4000001/cgroup.freeze", "1");

        write_rel("LOCALTASKER_1002_4000001/cgroup.events", "frozen 0\n");
        if (cgroups_thaw_job(&j) == 0)
            pass("v2 thaw writes cgroup.freeze=0 and waits on events");
        else
            fail("v2 thaw failed");
        expect_content("v2 cgroup.freeze set to 0 after thaw",
                       "LOCALTASKER_1002_4000001/cgroup.freeze", "0");
    }

    /* 5. MPI PID Cleaner membership scan obtains every PID */
    {
        struct CgroupMember *members = NULL;
        size_t count = 0;
        int rc;
        int found = 0;
        {
            char dir[1024];
            snprintf(dir, sizeof(dir), "%s/LOCALTASKER_3001_111", fake_root);
            mkdir(dir, 0755);
        }
        write_rel("LOCALTASKER_3001_111/cgroup.procs", "1001\n1002\n1003\n");
        rc = cgroups_collect_members(&members, &count);
        for (size_t i = 0; i < count; i++) {
            if (members[i].jobid == 3001 && members[i].job_pid == 111 &&
                (members[i].proc_pid == 1001 ||
                 members[i].proc_pid == 1002 ||
                 members[i].proc_pid == 1003))
                found++;
        }
        if (rc == 0 && found == 3)
            pass("v2 collect_members returns all PIDs from cgroup.procs");
        else
            fail("v2 collect_members rc=%d count=%zu matching=%d",
                 rc, count, found);
        free(members);
    }

    /* 6. restart recovery: claim active job, clean stale cgroup */
    {
        struct Job active;
        struct CpuAlloc *bad_alloc;
        pid_t me = getpid();
        char rel[256];
        char dir[1024];

        memset(&active, 0, sizeof(active));
        active.jobid = 2001;
        active.pid = me;
        active.state = RUNNING;
        active.num_slots = 4;
        fake_job = &active;
        vec_init(&active_jobs);
        vec_push(&active_jobs, &active);

        snprintf(dir, sizeof(dir), "%s/LOCALTASKER_2001_%d",
                 fake_root, (int)me);
        mkdir(dir, 0755);
        snprintf(rel, sizeof(rel), "LOCALTASKER_2001_%d/cpuset.cpus",
                 (int)me);
        write_rel(rel, "0-3");
        snprintf(rel, sizeof(rel), "LOCALTASKER_2001_%d/cpuset.mems",
                 (int)me);
        write_rel(rel, "0");
        snprintf(rel, sizeof(rel), "LOCALTASKER_2001_%d/cgroup.procs",
                 (int)me);
        write_rel(rel, "1\n");

        /* stale dir with a dead encoded PID */
        snprintf(dir, sizeof(dir), "%s/LOCALTASKER_1999_4000003",
                 fake_root);
        mkdir(dir, 0755);
        write_rel("LOCALTASKER_1999_4000003/cpuset.cpus", "0-1");

        claimed_jobid = 0;
        claimed_alloc = NULL;
        cgroups_restore_all_cpu_bind();
        if (claimed_jobid == 2001 && claimed_alloc != NULL &&
            claimed_alloc->count == 4)
            pass("v2 restart restores CPU allocation from cpuset.cpus");
        else
            fail("v2 restart did not claim active job (jobid=%d)", claimed_jobid);
        if (!job_dir_exists(1999, 4000003))
            pass("v2 restart cleans stale dead-PID cgroup");
        else
            fail("v2 restart left stale cgroup behind");

        bad_alloc = claimed_alloc;
        free(bad_alloc);
        vec_destroy(&active_jobs);
    }

    /* 7. job cleanup removes unified cgroup */
    {
        struct Job j;
        memset(&j, 0, sizeof(j));
        j.jobid = 4001;
        j.pid = 4000002;
        j.state = PAUSE;
        j.num_slots = 1;
        cgroups_create_job(&j);
        cgroups_clean_job(&j);
        if (!job_dir_exists(4001, 4000002))
            pass("v2 job cleanup removes unified job cgroup");
        else
            fail("v2 job cleanup left cgroup behind");
    }

    if (failures == 0) {
        printf("\nresult pass (all checks ok)\n");
        return 0;
    }
    printf("\nresult FAIL (%d)\n", failures);
    return 1;
}
EOF

CC=${CC:-cc}
CFLAGS="-std=gnu11 -Wall -Wextra -Wno-format-truncation -g -DCGROUP_V2 -DLT_CPU_BIND"
CFLAGS="$CFLAGS -DLT_CGROUP_ROOT=\"$FAKE\""

hdr "build cgroups.c (CGROUP_V2=1 LT_CPU_BIND=1, fake root)"
# shellcheck disable=SC2086
if "$CC" $CFLAGS -I"$INC" -I"$REPO/src" \
    "$WORK/harness.c" "$REPO/src/cgroups.c" "$REPO/src/vec.c" \
    -Wl,--wrap=mkdir -Wl,--wrap=rmdir -lpthread \
    -o "$WORK/harness" >"$WORK/build.log" 2>&1; then
    ok "harness built without root"
else
    bad "harness build failed"
    sed 's/^/    /' "$WORK/build.log"
    exit 1
fi

hdr "run v2 code paths against fake cgroup tree"
if "$WORK/harness" >"$WORK/run.log" 2>&1; then
    cat "$WORK/run.log"
    PASS=$((PASS + $(grep -c '^  ok    ' "$WORK/run.log")))
    # harness prints its own FAIL lines; count them too
    F=$(grep -c '^  FAIL  ' "$WORK/run.log" || true)
    FAIL=$((FAIL + F))
else
    cat "$WORK/run.log"
    F=$(grep -c '^  FAIL  ' "$WORK/run.log" || true)
    PASS=$((PASS + $(grep -c '^  ok    ' "$WORK/run.log")))
    FAIL=$((FAIL + F + 1))
    bad "harness exited non-zero"
fi

printf '\nresult pass=%d fail=%d\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
