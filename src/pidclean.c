/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    pidclean.c — MPI PID Cleaner.

    Background thread, one scan every 60 s:
      1. pgrep - selects candidate PIDs by the configured regex (process name).
      2. /proc/PID/exe + path whitelist + process group membership.
      3. /proc/PID/cgroup + active-job snapshot decides whether the process
         (or any of its descendants) belongs to a LocalTasker job.
      4. Unowned candidates start a timeout; once expired the full process
         tree is terminated (children first, SIGTERM then SIGKILL).

    The thread never touches active_jobs directly: the main server loop calls
    pidclean_refresh_jobs() to publish a small guarded snapshot. Only /proc,
    /sys (via cgroups.c) and the process table are inspected from the thread.
*/
#ifdef ENABLE_PID_CLEANER

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <stdarg.h>

#include "pidclean.h"
#include "config.h"
#include "jobs.h"
#include "cgroups.h"
#include "runtime_limit.h"
#include "error.h"

#ifndef PIDCLEAN_SCAN_INTERVAL_SEC
#define PIDCLEAN_SCAN_INTERVAL_SEC 60
#endif
#define PIDCLEAN_TERM_GRACE_MS 2000
#define PIDCLEAN_POLL_MS 100

/* ---- configuration owned by the thread -------------------------------- */

struct PidCleanContext {
    char select[PIDCLEAN_SELECT_MAX];
    char group[PIDCLEAN_GROUP_MAX];
    int timeout;
    gid_t gid;
    int path_count;
    char paths[PIDCLEAN_MAX_PATHS][CONFIG_PATH_MAX];
    char canon_paths[PIDCLEAN_MAX_PATHS][CONFIG_PATH_MAX];
    int canon_ok[PIDCLEAN_MAX_PATHS];
};

static struct PidCleanContext g_ctx;

/* ---- active-job snapshot (main thread writes, cleaner reads) ----------- */

struct JobSnap {
    int jobid;
    pid_t pid;
};

static pthread_mutex_t g_snap_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct JobSnap *g_snap;
static size_t g_snap_count;

/* ---- thread control ---------------------------------------------------- */

static pthread_t g_thread;
static pthread_mutex_t g_ctrl_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ctrl_cond = PTHREAD_COND_INITIALIZER;
static int g_stop_requested;
static int g_thread_created;
static int g_active;

/* ---- cache ------------------------------------------------------------- */

struct PIDCleanEntry {
    pid_t pid;
    int job_id;              /* 0 = unowned, waiting for timeout */
    time_t first_seen;       /* monotonic seconds; only when job_id == 0 */
    unsigned long long starttime; /* /proc/PID/stat field 22 */
};

static struct PIDCleanEntry *g_cache;
static size_t g_cache_count;
static size_t g_cache_cap;

/* ---- small helpers ----------------------------------------------------- */

static void pc_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

static int stop_requested(void) {
    int v;
    pthread_mutex_lock(&g_ctrl_mutex);
    v = g_stop_requested;
    pthread_mutex_unlock(&g_ctrl_mutex);
    return v;
}

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        if (stop_requested()) return;
    }
}

void pidclean_refresh_jobs(void) {
    size_t n, i, cnt = 0;
    struct JobSnap *fresh = NULL;

    if (!g_active) return;
    n = vec_size(&active_jobs);
    if (n > 0) {
        fresh = (struct JobSnap *)calloc(n, sizeof(*fresh));
        if (fresh == NULL) return;
    }
    for (i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p == NULL) continue;
        if (p->pid <= 0) continue;
        if (p->state == FINISHED || p->state == SKIPPED) continue;
        fresh[cnt].jobid = p->jobid;
        fresh[cnt].pid = p->pid;
        cnt++;
    }

    pthread_mutex_lock(&g_snap_mutex);
    free(g_snap);
    g_snap = fresh;
    g_snap_count = cnt;
    pthread_mutex_unlock(&g_snap_mutex);
}

/* Strict match: job id and the PID encoded in the cgroup name both match a
 * currently active job's root PID. */
static int snapshot_job_owned(int jobid, pid_t owner_pid) {
    size_t i;
    int found = 0;
    if (jobid <= 0 || owner_pid <= 0) return 0;
    pthread_mutex_lock(&g_snap_mutex);
    for (i = 0; i < g_snap_count; i++) {
        if (g_snap[i].jobid == jobid && g_snap[i].pid == owner_pid) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_snap_mutex);
    return found;
}

static int snapshot_job_active(int jobid) {
    size_t i;
    int found = 0;
    if (jobid <= 0) return 0;
    pthread_mutex_lock(&g_snap_mutex);
    for (i = 0; i < g_snap_count; i++) {
        if (g_snap[i].jobid == jobid) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_snap_mutex);
    return found;
}

/* Parse /proc/PID/stat: process state (field 3), ppid (field 4) and
 * starttime (field 22, clock ticks since boot). Returns 0 if the process
 * disappeared or the file is malformed. */
static int proc_stat_info(pid_t pid, pid_t *ppid_out, unsigned long long *start_out,
                          char *state_out) {
    char path[64];
    char buf[2048];
    FILE *fp;
    char *p;
    int field;
    pid_t ppid = 0;
    unsigned long long start = 0;
    char state = 0;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    fp = fopen(path, "r");
    if (fp == NULL) return 0;
    if (fgets(buf, sizeof(buf), fp) == NULL) {
        fclose(fp);
        return 0;
    }
    fclose(fp);

    /* comm may contain spaces and parentheses; the last ')' ends it. */
    p = strrchr(buf, ')');
    if (p == NULL) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return 0;
    state = *p;
    p++;

    for (field = 4; field <= 22; field++) {
        char *end;
        unsigned long long v;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') return 0;
        errno = 0;
        v = strtoull(p, &end, 10);
        if (end == p || errno == ERANGE) return 0;
        if (field == 4) ppid = (pid_t)v;
        if (field == 22) start = v;
        p = end;
    }

    if (ppid_out != NULL) *ppid_out = ppid;
    if (start_out != NULL) *start_out = start;
    if (state_out != NULL) *state_out = state;
    return 1;
}

static int pid_matches_identity(pid_t pid, unsigned long long starttime) {
    unsigned long long cur;
    if (pid <= 1) return 0;
    if (!proc_stat_info(pid, NULL, &cur, NULL)) return 0;
    return cur == starttime;
}

/* Live means identity matches and the process is not a zombie/dead task. */
static int pid_is_live(pid_t pid, unsigned long long starttime) {
    unsigned long long cur;
    char state = 0;
    if (pid <= 1) return 0;
    if (!proc_stat_info(pid, NULL, &cur, &state)) return 0;
    if (cur != starttime) return 0;
    return state != 'Z' && state != 'X';
}

/* Does the process's real/effective group or supplementary group list include
 * `gid`? /proc/PID/status reflects the credentials of the running process. */
static int status_has_gid(pid_t pid, gid_t gid) {
    char path[64];
    char line[1024];
    FILE *fp;

    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    fp = fopen(path, "r");
    if (fp == NULL) return 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p;
        if (strncmp(line, "Gid:", 4) == 0) {
            p = line + 4;
        } else if (strncmp(line, "Groups:", 7) == 0) {
            p = line + 7;
        } else {
            continue;
        }
        while (*p != '\0') {
            char *end;
            unsigned long v;
            while (*p == ' ' || *p == '\t' || *p == '\n') p++;
            if (*p == '\0') break;
            errno = 0;
            v = strtoul(p, &end, 10);
            if (end == p) break;
            if (v == (unsigned long)gid) {
                fclose(fp);
                return 1;
            }
            p = end;
        }
        /* Gid line matched; Groups line may also be present. Continue. */
    }
    fclose(fp);
    return 0;
}

static int read_exe_path(pid_t pid, char *buf, size_t size) {
    char path[64];
    ssize_t len;
    const char deleted[] = " (deleted)";
    size_t dlen = sizeof(deleted) - 1;

    snprintf(path, sizeof(path), "/proc/%d/exe", (int)pid);
    len = readlink(path, buf, size - 1);
    if (len <= 0) return 0;
    buf[len] = '\0';
    if ((size_t)len > dlen && strcmp(buf + len - dlen, deleted) == 0)
        buf[len - dlen] = '\0';
    return 1;
}

static int path_is_whitelisted(const char *exe) {
    int i;
    for (i = 0; i < g_ctx.path_count; i++) {
        if (strcmp(exe, g_ctx.paths[i]) == 0) return 1;
        if (g_ctx.canon_ok[i] && strcmp(exe, g_ctx.canon_paths[i]) == 0)
            return 1;
    }
    return 0;
}

/* ---- /proc snapshot ---------------------------------------------------- */

struct ProcEntry {
    pid_t pid;
    pid_t ppid;
    unsigned long long starttime;
};

/* Active (jobid, process pid) pairs collected from job cgroup.procs files
 * and filtered against the main thread's active-job snapshot. */
struct ActiveMember {
    int jobid;
    pid_t proc_pid;
};

static int proc_snapshot(struct ProcEntry **out, size_t *out_count) {
    DIR *dir;
    struct dirent *ent;
    struct ProcEntry *arr = NULL;
    size_t count = 0, cap = 0;

    *out = NULL;
    *out_count = 0;
    dir = opendir("/proc");
    if (dir == NULL) return -1;

    while ((ent = readdir(dir)) != NULL) {
        char *end;
        long v;
        pid_t pid;
        struct ProcEntry e;

        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') continue;
        errno = 0;
        v = strtol(ent->d_name, &end, 10);
        if (errno != 0 || *end != '\0' || v <= 0) continue;
        pid = (pid_t)v;
        if (!proc_stat_info(pid, &e.ppid, &e.starttime, NULL)) continue;
        e.pid = pid;
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 256;
            struct ProcEntry *n =
                (struct ProcEntry *)realloc(arr, ncap * sizeof(*n));
            if (n == NULL) {
                free(arr);
                closedir(dir);
                return -1;
            }
            arr = n;
            cap = ncap;
        }
        arr[count++] = e;
    }
    closedir(dir);
    *out = arr;
    *out_count = count;
    return 0;
}

static struct ProcEntry *proc_find(struct ProcEntry *procs, size_t count,
                                   pid_t pid) {
    size_t i;
    for (i = 0; i < count; i++)
        if (procs[i].pid == pid) return &procs[i];
    return NULL;
}

/* ---- candidate discovery via pgrep ------------------------------------- */

static int append_pid(pid_t **arr, size_t *count, size_t *cap, pid_t pid) {
    size_t i;
    for (i = 0; i < *count; i++)
        if ((*arr)[i] == pid) return 0;
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 32;
        pid_t *n = (pid_t *)realloc(*arr, ncap * sizeof(*n));
        if (n == NULL) return -1;
        *arr = n;
        *cap = ncap;
    }
    (*arr)[(*count)++] = pid;
    return 0;
}

/* Run `pgrep -- <select>` with a pipe (no shell, so the regex is never
 * interpreted by a shell). Returns 0 on success, -1 on failure. */
static int run_pgrep(const char *pattern, pid_t **out, size_t *out_count) {
    int outp[2], errp[2];
    pid_t child;
    FILE *fp = NULL;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    pid_t *pids = NULL;
    size_t npids = 0, pcap = 0;
    int exec_errno = 0;
    ssize_t er;
    int status;
    pid_t w;

    *out = NULL;
    *out_count = 0;
    if (pipe(outp) != 0) return -1;
    if (pipe(errp) != 0) {
        close(outp[0]);
        close(outp[1]);
        return -1;
    }
    if (fcntl(errp[1], F_SETFD, FD_CLOEXEC) != 0) {
        /* Best effort; exec failure reporting simply becomes unavailable. */
    }

    child = fork();
    if (child < 0) {
        close(outp[0]);
        close(outp[1]);
        close(errp[0]);
        close(errp[1]);
        return -1;
    }
    if (child == 0) {
        int devnull;
        int fd;
        close(outp[0]);
        close(errp[0]);
        if (dup2(outp[1], STDOUT_FILENO) < 0) _exit(127);
        if (outp[1] != STDOUT_FILENO) close(outp[1]);
        devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull != STDERR_FILENO) close(devnull);
        }
        for (fd = 3; fd < 1024; fd++)
            if (fd != errp[1]) close(fd);
        execlp("pgrep", "pgrep", "--", pattern, (char *)NULL);
        fd = errno;
        (void)write(errp[1], &fd, sizeof(fd));
        _exit(127);
    }

    close(outp[1]);
    close(errp[1]);

    fp = fdopen(outp[0], "r");
    if (fp == NULL) {
        close(outp[0]);
        close(errp[0]);
        /* Reap or ignore (SIGCHLD is SIG_IGN in the server). */
        do { w = waitpid(child, &status, 0); } while (w < 0 && errno == EINTR);
        return -1;
    }
    for (;;) {
        char tmp[4096];
        size_t n = fread(tmp, 1, sizeof(tmp), fp);
        if (n > 0) {
            if (len + n + 1 > cap) {
                size_t ncap = cap ? cap * 2 : 4096;
                char *nb;
                while (ncap < len + n + 1) ncap *= 2;
                nb = (char *)realloc(buf, ncap);
                if (nb == NULL) {
                    free(buf);
                    fclose(fp);
                    close(errp[0]);
                    do { w = waitpid(child, &status, 0); }
                    while (w < 0 && errno == EINTR);
                    return -1;
                }
                buf = nb;
                cap = ncap;
            }
            memcpy(buf + len, tmp, n);
            len += n;
        }
        if (n < sizeof(tmp)) {
            if (ferror(fp) && errno == EINTR) {
                clearerr(fp);
                continue;
            }
            break;
        }
    }
    fclose(fp);
    if (buf != NULL) buf[len] = '\0';

    er = read(errp[0], &exec_errno, sizeof(exec_errno));
    close(errp[0]);
    do { w = waitpid(child, &status, 0); } while (w < 0 && errno == EINTR);

    if (er == (ssize_t)sizeof(exec_errno)) {
        pc_log("[pidclean] cannot run pgrep: %s\n", strerror(exec_errno));
        free(buf);
        return -1;
    }

    if (buf != NULL) {
        char *line = buf;
        while (*line != '\0') {
            char *nl = strchr(line, '\n');
            char *end;
            long v;
            if (nl != NULL) *nl = '\0';
            errno = 0;
            v = strtol(line, &end, 10);
            if (errno == 0 && end != line && *end == '\0' && v > 1
                && v != (long)getpid()) {
                if (append_pid(&pids, &npids, &pcap, (pid_t)v) != 0) break;
            }
            if (nl == NULL) break;
            line = nl + 1;
        }
    }
    free(buf);
    *out = pids;
    *out_count = npids;
    return 0;
}

/* ---- ownership resolution ---------------------------------------------- */

static int managed_job_for_pid(const struct ActiveMember *active,
                               size_t nactive, pid_t pid) {
    size_t i;
    for (i = 0; i < nactive; i++)
        if (active[i].proc_pid == pid) return active[i].jobid;
    return 0;
}

/* Search descendants of `root` for a member of an active LocalTasker job.
 * Membership was already read from the job cgroups, so this only walks the
 * /proc parent map (no per-pid cgroup reads). */
static int descendant_job_owner(const struct ActiveMember *active,
                                size_t nactive, struct ProcEntry *procs,
                                size_t nprocs, pid_t root) {
    pid_t *queue = NULL;
    size_t qcap, qcount = 0, head = 0;
    int found = 0;

    if (nprocs == 0) return 0;
    qcap = nprocs + 1;
    queue = (pid_t *)malloc(qcap * sizeof(*queue));
    if (queue == NULL) return 0;
    queue[qcount++] = root;

    while (head < qcount && !found) {
        pid_t cur = queue[head++];
        size_t i;
        for (i = 0; i < nprocs; i++) {
            pid_t child = procs[i].pid;
            int seen = 0;
            size_t j;
            int jobid;

            if (procs[i].ppid != cur || child == root) continue;
            for (j = 0; j < qcount; j++)
                if (queue[j] == child) { seen = 1; break; }
            if (seen) continue;
            if (qcount >= qcap) break;
            queue[qcount++] = child;

            jobid = managed_job_for_pid(active, nactive, child);
            if (jobid > 0) {
                found = jobid;
                break;
            }
        }
    }
    free(queue);
    return found;
}

/* Decide whether pid belongs to an active job right now, using the cgroup
 * member snapshot, its process tree, or a still-valid cache association. */
static int resolve_ownership(const struct ActiveMember *active, size_t nactive,
                             struct ProcEntry *procs, size_t nprocs,
                             pid_t pid, unsigned long long starttime,
                             const struct PIDCleanEntry *old) {
    int jobid;

    jobid = managed_job_for_pid(active, nactive, pid);
    if (jobid > 0) return jobid;

    jobid = descendant_job_owner(active, nactive, procs, nprocs, pid);
    if (jobid > 0) return jobid;

    if (old != NULL && old->job_id > 0 && old->starttime == starttime
        && snapshot_job_active(old->job_id))
        return old->job_id;

    return 0;
}

/* ---- cache helpers ----------------------------------------------------- */

static struct PIDCleanEntry *cache_find(struct PIDCleanEntry *arr,
                                        size_t count, pid_t pid,
                                        unsigned long long starttime) {
    size_t i;
    for (i = 0; i < count; i++)
        if (arr[i].pid == pid && arr[i].starttime == starttime) return &arr[i];
    return NULL;
}

static int cache_append(struct PIDCleanEntry **arr, size_t *count, size_t *cap,
                        const struct PIDCleanEntry *e) {
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 32;
        struct PIDCleanEntry *n =
            (struct PIDCleanEntry *)realloc(*arr, ncap * sizeof(*n));
        if (n == NULL) return -1;
        *arr = n;
        *cap = ncap;
    }
    (*arr)[(*count)++] = *e;
    return 0;
}

/* ---- process tree cleanup ---------------------------------------------- */

struct KillTarget {
    pid_t pid;
    unsigned long long starttime;
};

static int target_contains(struct KillTarget *t, size_t count, pid_t pid) {
    size_t i;
    for (i = 0; i < count; i++)
        if (t[i].pid == pid) return 1;
    return 0;
}

static int target_append(struct KillTarget **arr, size_t *count, size_t *cap,
                         pid_t pid, unsigned long long starttime) {
    if (pid <= 1 || pid == getpid()) return 0;
    if (target_contains(*arr, *count, pid)) return 0;
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 32;
        struct KillTarget *n =
            (struct KillTarget *)realloc(*arr, ncap * sizeof(*n));
        if (n == NULL) return -1;
        *arr = n;
        *cap = ncap;
    }
    (*arr)[*count].pid = pid;
    (*arr)[*count].starttime = starttime;
    (*count)++;
    return 0;
}

/* Append root and every recursive descendant found in `procs`, preserving
 * their starttime identities. Existing targets are skipped. */
static int gather_tree(struct ProcEntry *procs, size_t nprocs, pid_t root,
                       unsigned long long root_start,
                       struct KillTarget **targets, size_t *count, size_t *cap) {
    size_t head = 0;
    if (target_append(targets, count, cap, root, root_start) != 0) return -1;
    /* Only expand targets newly added from `root`; walking from the index of
     * root is enough because pre-existing entries are not expanded here. */
    for (;;) {
        /* Find root's position (0 if list was empty) and walk from there. */
        size_t start_idx = 0;
        size_t i;
        for (i = 0; i < *count; i++)
            if ((*targets)[i].pid == root && (*targets)[i].starttime == root_start)
                start_idx = i;
        head = start_idx;
        break;
    }
    while (head < *count) {
        pid_t cur = (*targets)[head++].pid;
        size_t i;
        for (i = 0; i < nprocs; i++) {
            if (procs[i].ppid != cur) continue;
            if (procs[i].pid == cur) continue;
            if (target_append(targets, count, cap, procs[i].pid,
                              procs[i].starttime) != 0)
                return -1;
        }
    }
    return 0;
}

static int any_target_live(struct KillTarget *targets, size_t count) {
    size_t i;
    for (i = 0; i < count; i++)
        if (pid_is_live(targets[i].pid, targets[i].starttime)) return 1;
    return 0;
}

/* Send a signal in reverse order (deepest children before their parents),
 * re-verifying the /proc starttime identity for every PID first. */
static void signal_targets(struct KillTarget *targets, size_t count, int sig) {
    size_t i = count;
    while (i > 0) {
        struct KillTarget *t = &targets[--i];
        unsigned long long cur;
        char state = 0;
        if (t->pid <= 1 || t->pid == getpid()) continue;
        if (!proc_stat_info(t->pid, NULL, &cur, &state)) continue;
        if (cur != t->starttime) continue; /* PID was reused: never kill */
        if (state == 'Z' || state == 'X') continue;
        if (kill(t->pid, sig) != 0 && errno != ESRCH)
            pc_log("[pidclean] kill(%d, %d) failed: %s\n", (int)t->pid, sig,
                   strerror(errno));
    }
}

/* Terminate the entire process tree rooted at `root`. The process tree can
 * change between discovery and signaling, so each PID's starttime is
 * re-verified before any signal and the tree is refreshed before SIGKILL. */
static void kill_process_tree(pid_t root, unsigned long long root_start) {
    struct ProcEntry *procs = NULL;
    size_t nprocs = 0;
    struct KillTarget *targets = NULL;
    size_t count = 0, cap = 0;
    int elapsed = 0;

    if (!pid_matches_identity(root, root_start)) return;
    if (proc_snapshot(&procs, &nprocs) != 0) return;

    if (gather_tree(procs, nprocs, root, root_start, &targets, &count, &cap) != 0) {
        free(targets);
        free(procs);
        return;
    }
    free(procs);
    procs = NULL;
    nprocs = 0;

    pc_log("[pidclean] terminating process tree pid=%d (%zu process(es))\n",
           (int)root, count);
    signal_targets(targets, count, SIGTERM);

    while (elapsed < PIDCLEAN_TERM_GRACE_MS) {
        if (!any_target_live(targets, count)) break;
        if (stop_requested()) break;
        sleep_ms(PIDCLEAN_POLL_MS);
        elapsed += PIDCLEAN_POLL_MS;
    }

    /* Re-scan: new children may have been spawned, or parents may have
     * exited while children remain. Keep every still-live original target
     * plus any descendants it currently has, then SIGKILL children first. */
    if (any_target_live(targets, count)) {
        struct ProcEntry *fresh = NULL;
        size_t nfresh = 0;
        if (proc_snapshot(&fresh, &nfresh) == 0) {
            struct KillTarget *final = NULL;
            size_t fcount = 0, fcap = 0;
            size_t i;
            for (i = 0; i < count; i++) {
                if (!pid_is_live(targets[i].pid, targets[i].starttime))
                    continue;
                gather_tree(fresh, nfresh, targets[i].pid,
                            targets[i].starttime, &final, &fcount, &fcap);
            }
            free(fresh);
            signal_targets(final, fcount, SIGKILL);
            free(final);
        } else {
            signal_targets(targets, count, SIGKILL);
        }
    }
    free(targets);
}

/* ---- one scan ---------------------------------------------------------- */

static int active_member_append(struct ActiveMember **arr, size_t *count,
                                size_t *cap, int jobid, pid_t proc_pid) {
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        struct ActiveMember *n =
            (struct ActiveMember *)realloc(*arr, ncap * sizeof(*n));
        if (n == NULL) return -1;
        *arr = n;
        *cap = ncap;
    }
    (*arr)[*count].jobid = jobid;
    (*arr)[*count].proc_pid = proc_pid;
    (*count)++;
    return 0;
}

/* Build the managed-process set directly from job cgroup.procs files once per
 * scan, keeping only cgroups that still match an active job in the snapshot. */
static int collect_active_members(struct ActiveMember **out, size_t *out_count) {
    struct CgroupMember *members = NULL;
    size_t nmembers = 0, i;
    struct ActiveMember *active = NULL;
    size_t nactive = 0, cap = 0;

    *out = NULL;
    *out_count = 0;
    if (cgroups_collect_members(&members, &nmembers) != 0) return -1;
    for (i = 0; i < nmembers; i++) {
        if (!snapshot_job_owned(members[i].jobid, members[i].job_pid))
            continue;
        if (active_member_append(&active, &nactive, &cap, members[i].jobid,
                                 members[i].proc_pid) != 0) {
            free(members);
            free(active);
            return -1;
        }
    }
    free(members);
    *out = active;
    *out_count = nactive;
    return 0;
}

static void scan_once(void) {
    pid_t *pids = NULL;
    size_t npids = 0;
    struct ProcEntry *procs = NULL;
    size_t nprocs = 0;
    struct ActiveMember *active = NULL;
    size_t nactive = 0;
    struct PIDCleanEntry *next = NULL;
    size_t next_count = 0, next_cap = 0;
    time_t now = get_monotonic_sec();
    size_t i;

    if (run_pgrep(g_ctx.select, &pids, &npids) != 0) return;
    if (proc_snapshot(&procs, &nprocs) != 0) {
        free(pids);
        return;
    }
    if (collect_active_members(&active, &nactive) != 0) {
        /* Never misclassify managed processes as orphans if cgroups cannot
         * be read; skip this round and try again next interval. */
        pc_log("[pidclean] cannot read local-tasker cgroups; skipping scan\n");
        free(pids);
        free(procs);
        return;
    }

    for (i = 0; i < npids; i++) {
        pid_t pid = pids[i];
        struct ProcEntry *pe;
        char exe[PATH_MAX];
        unsigned long long start;
        struct PIDCleanEntry *old;
        int jobid;
        time_t first_seen;
        struct PIDCleanEntry entry;

        if (pid <= 1 || pid == getpid()) continue;
        pe = proc_find(procs, nprocs, pid);
        if (pe == NULL) continue;
        if (!status_has_gid(pid, g_ctx.gid)) continue;
        if (!read_exe_path(pid, exe, sizeof(exe))) continue;
        if (!path_is_whitelisted(exe)) continue;

        start = pe->starttime;
        old = cache_find(g_cache, g_cache_count, pid, start);
        jobid = resolve_ownership(active, nactive, procs, nprocs, pid, start,
                                  old);

        if (jobid > 0) {
            if (old == NULL || old->job_id != jobid)
                pc_log("[pidclean] pid %d belongs to job %d\n", (int)pid,
                       jobid);
            entry.pid = pid;
            entry.job_id = jobid;
            entry.first_seen = 0;
            entry.starttime = start;
            if (cache_append(&next, &next_count, &next_cap, &entry) != 0)
                break;
            continue;
        }

        if (old != NULL && old->job_id == 0 && old->first_seen > 0) {
            first_seen = old->first_seen;
        } else {
            first_seen = now;
            if (old != NULL && old->job_id > 0)
                pc_log("[pidclean] pid %d no longer belongs to job %d\n",
                       (int)pid, old->job_id);
            else
                pc_log("[pidclean] tracking unowned pid %d (timeout %ds)\n",
                       (int)pid, g_ctx.timeout);
        }

        if (now - first_seen >= (time_t)g_ctx.timeout) {
            /* Last ownership check immediately before cleanup: the process
             * may have been adopted by a job during the timeout. */
            unsigned long long cur;
            int adopted = resolve_ownership(active, nactive, procs, nprocs,
                                            pid, start, NULL);
            if (adopted > 0) {
                pc_log("[pidclean] pid %d adopted by job %d before cleanup\n",
                       (int)pid, adopted);
                entry.pid = pid;
                entry.job_id = adopted;
                entry.first_seen = 0;
                entry.starttime = start;
                if (cache_append(&next, &next_count, &next_cap, &entry) != 0)
                    break;
                continue;
            }
            if (proc_stat_info(pid, NULL, &cur, NULL) && cur == start) {
                pc_log("[pidclean] pid %d unowned for %lds; cleaning up\n",
                       (int)pid, (long)(now - first_seen));
                kill_process_tree(pid, start);
            }
            /* Do not cache after a cleanup attempt; if the process somehow
             * survives, the next scan starts a fresh timeout. */
            continue;
        }

        entry.pid = pid;
        entry.job_id = 0;
        entry.first_seen = first_seen;
        entry.starttime = start;
        if (cache_append(&next, &next_count, &next_cap, &entry) != 0) break;
    }

    free(pids);
    free(procs);
    free(active);
    free(g_cache);
    g_cache = next;
    g_cache_count = next_count;
    g_cache_cap = next_cap;
}

/* ---- thread and lifecycle ---------------------------------------------- */

static void *pidclean_thread(void *arg) {
    (void)arg;
    while (!stop_requested()) {
        struct timespec ts;
        int stopping;

        scan_once();

        pthread_mutex_lock(&g_ctrl_mutex);
        if (!g_stop_requested) {
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += PIDCLEAN_SCAN_INTERVAL_SEC;
            while (!g_stop_requested) {
                if (pthread_cond_timedwait(&g_ctrl_cond, &g_ctrl_mutex, &ts)
                    == ETIMEDOUT)
                    break;
            }
        }
        stopping = g_stop_requested;
        pthread_mutex_unlock(&g_ctrl_mutex);
        if (stopping) break;
    }
    free(g_cache);
    g_cache = NULL;
    g_cache_count = 0;
    g_cache_cap = 0;
    return NULL;
}

int pidclean_is_active(void) { return g_active; }

int pidclean_start(const struct LtPidCleanConfig *cfg) {
    struct group *gr;
    int i;

#ifdef LT_DEBUG_BUILD
    /* Debug builds have no cgroups, so job ownership cannot be verified.
     * Running the cleaner there would misclassify managed MPI jobs as
     * orphans, so keep it disabled. */
    if (cfg != NULL && cfg->path_count > 0)
        pc_log("[pidclean] disabled in debug build (no cgroups)\n");
    return -1;
#endif

    if (cfg == NULL || cfg->path_count <= 0) return -1; /* disabled by config */
    if (cfg->select[0] == '\0' || cfg->group[0] == '\0'
        || cfg->timeout <= 0)
        return -1;
    if (g_thread_created) return 0;

    memset(&g_ctx, 0, sizeof(g_ctx));
    snprintf(g_ctx.select, sizeof(g_ctx.select), "%s", cfg->select);
    snprintf(g_ctx.group, sizeof(g_ctx.group), "%s", cfg->group);
    g_ctx.timeout = cfg->timeout;
    g_ctx.path_count = cfg->path_count;
    if (g_ctx.path_count > PIDCLEAN_MAX_PATHS)
        g_ctx.path_count = PIDCLEAN_MAX_PATHS;
    for (i = 0; i < g_ctx.path_count; i++) {
        char resolved[PATH_MAX];
        snprintf(g_ctx.paths[i], sizeof(g_ctx.paths[i]), "%s",
                 cfg->paths[i]);
        g_ctx.canon_ok[i] = 0;
        if (realpath(g_ctx.paths[i], resolved) != NULL
            && strlen(resolved) < sizeof(g_ctx.canon_paths[i])) {
            snprintf(g_ctx.canon_paths[i], sizeof(g_ctx.canon_paths[i]),
                     "%s", resolved);
            g_ctx.canon_ok[i] = 1;
        }
    }

    gr = getgrnam(g_ctx.group);
    if (gr == NULL) {
        pc_log("[pidclean] group '%s' not found; MPI PID Cleaner disabled\n",
               g_ctx.group);
        return -1;
    }
    g_ctx.gid = gr->gr_gid;

    g_stop_requested = 0;
    g_cache = NULL;
    g_cache_count = 0;
    g_cache_cap = 0;
    g_active = 1;
    /* Called from the main server thread: publish the restored/current jobs
     * before the cleaner can perform its first scan. */
    pidclean_refresh_jobs();
    if (pthread_create(&g_thread, NULL, pidclean_thread, NULL) != 0) {
        g_active = 0;
        pc_log("[pidclean] cannot create background thread: %s\n",
               strerror(errno));
        return -1;
    }
    g_thread_created = 1;
    pc_log("[pidclean] MPI PID Cleaner started: select=\"%s\" group=%s "
           "timeout=%ds paths=%d interval=%ds\n", g_ctx.select, g_ctx.group,
           g_ctx.timeout, g_ctx.path_count, PIDCLEAN_SCAN_INTERVAL_SEC);
    return 0;
}

void pidclean_stop(void) {
    if (g_thread_created) {
        pthread_mutex_lock(&g_ctrl_mutex);
        g_stop_requested = 1;
        pthread_cond_broadcast(&g_ctrl_cond);
        pthread_mutex_unlock(&g_ctrl_mutex);
        pthread_join(g_thread, NULL);
        g_thread_created = 0;
    }
    g_active = 0;
    pthread_mutex_lock(&g_snap_mutex);
    free(g_snap);
    g_snap = NULL;
    g_snap_count = 0;
    pthread_mutex_unlock(&g_snap_mutex);
}

#endif /* ENABLE_PID_CLEANER */
