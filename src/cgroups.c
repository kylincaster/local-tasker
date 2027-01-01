#include "main.h"
#include "cgroups.h"
#include "error.h"
#include "list.h"
#include "user.h"
#include "error.h"
#include "version.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef LT_CPU_BIND
#include "cpu_bind.h"
#endif
#ifdef LT_GPU
#include "gpu.h"
#endif

/* ---- path constants ---- */

#define CGROUP_DIR              LT_CGROUP_ROOT

#ifdef CGROUP_V2

#define CGROUP_CONTROLLERS      CGROUP_DIR "/cgroup.controllers"
#define CGROUP_SUBTREE_CONTROL  CGROUP_DIR "/cgroup.subtree_control"
#define CGROUP_PROCS            "cgroup.procs"
#define CGROUP_CPU_MAX          "cpu.max"
#define CGROUP_FREEZE           "cgroup.freeze"
#define CGROUP_EVENTS           "cgroup.events"

#else

#define CGROUP_V1_CPU_DIR       CGROUP_DIR "/cpu"
#define CGROUP_V1_CPUACCT_DIR   CGROUP_DIR "/cpuacct"
#define CGROUP_V1_MEMORY_DIR    CGROUP_DIR "/memory"
#define CGROUP_V1_FREEZE_DIR    CGROUP_DIR "/freezer"

#endif /* CGROUP_V2 */

/* ---- shared helpers ---- */

static inline int cg_write(char const *path, char const *fmt, ...) {
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (len < 0) {
        fprintf(stderr, "Error: vsnprintf failed\n");
        return -1;
    }

    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "Error: open %s failed: %s\n", path, strerror(errno));
        return -1;
    }

    ssize_t ret = write(fd, buf, len);
    if (ret != len) {
        fprintf(stderr, "Error: write %s failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

static inline int cg_mkdir(char const *path) {
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "Error: failed to create %s: %s\n in cg_mkdir()", path,
                strerror(errno));
        return -1;
    }
    return 0;
}

/* Same as cg_write() but silent on failure. Used by the optional accounting
 * controllers: a kernel without cpuacct/memory accounting must not spam the
 * server output, and monitoring is allowed to degrade to "not available". */
static inline int cg_try_write(char const *path, char const *fmt, ...) {
    char buf[256];
    va_list ap;
    int len;
    int fd;
    ssize_t ret;

    va_start(ap, fmt);
    len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len < 0)
        return -1;

    fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    ret = write(fd, buf, (size_t)len);
    close(fd);
    return ret == len ? 0 : -1;
}

static inline void cg_group_name(int jobid, pid_t pid, char *buf, size_t size) {
    snprintf(buf, size, CGROUP_PATTERN, jobid, pid);
}

#if defined(CGROUP_V2) && !defined(LT_DEBUG_BUILD)
/* Match a whole whitespace-separated token. A plain strstr() is wrong for
 * cgroup controller lists because "cpu" is a substring of "cpuset". */
static int cg_has_token(const char *line, const char *token)
{
    size_t tlen = strlen(token);
    const char *p = line;

    while (p != NULL && *p != '\0') {
        const char *start;
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        if (*p == '\0')
            break;
        start = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' &&
               *p != '\r')
            p++;
        /* The kernel prints subtree_control without +/- markers, but accept
         * a leading marker as well (a plain-file test emulator may keep the
         * literal "+cpu" that was written). */
        if (p - start > 1 && (*start == '+' || *start == '-')) {
            start++;
        }
        if ((size_t)(p - start) == tlen && strncmp(start, token, tlen) == 0)
            return 1;
    }
    return 0;
}

/* Read the single-line controller list files. Returns 0 on success. */
static int cg_read_first_line(const char *path, char *buf, size_t size)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL)
        return -1;
    buf[0] = '\0';
    if (fgets(buf, (int)size, fp) == NULL) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    buf[strcspn(buf, "\r\n")] = '\0';
    return 0;
}
#endif /* CGROUP_V2 && !LT_DEBUG_BUILD */

/* ================================================================
 *  Internal implementations — v1 or v2, selected at compile time
 * ================================================================ */
#ifdef LT_DEBUG_BUILD
/* Debug builds never touch cgroups: the whole v1/v2 internal layer is skipped
 * (it would otherwise define unused statics and clash with the no-op public
 * interface further down). Only the pure cpuset-list helpers stay compiled. */
#else
#ifdef CGROUP_V2

/* ---- v2 internal ---- */

/* Enable one controller in the root subtree_control. Writing "+name" when it
 * is already enabled is unnecessary (and on a fake test tree a plain file
 * write would overwrite the list instead of merging), so check first. */
static int cgroups_v2_enable_controller(const char *name)
{
    char cur[256] = "";
    char op[64];
    char verify[256] = "";

    if (cg_read_first_line(CGROUP_SUBTREE_CONTROL, cur, sizeof(cur)) == 0 &&
        cg_has_token(cur, name))
        return 0;

    snprintf(op, sizeof(op), "+%s", name);
    if (cg_write(CGROUP_SUBTREE_CONTROL, "%s", op) != 0)
        return -1;

    if (cg_read_first_line(CGROUP_SUBTREE_CONTROL, verify, sizeof(verify)) != 0 ||
        !cg_has_token(verify, name)) {
        warning("cgroup v2: '%s' controller not propagated to %s (got \"%s\"). "
                "Check parent cgroup subtree_control.",
                name, CGROUP_SUBTREE_CONTROL, verify);
        return -1;
    }
    return 0;
}

void cgroups_v2_init(void) {
    char controllers[256] = "";
    if (cg_read_first_line(CGROUP_CONTROLLERS, controllers,
                           sizeof(controllers)) != 0) {
        error("cgroup v2: cannot open %s.\n"
              "This binary was built with CGROUP_V2=1 (cgroups " LT_MAKE_STR(LT_CG_VARIANT) "), "
              "but this host does not provide the unified v2 hierarchy.\n"
              "For a cgroups v1 host rebuild with a plain `make` "
              "(no CGROUP_V2). Check with `local-tasker -V`.",
              CGROUP_CONTROLLERS);
    }

    int has_cpu = cg_has_token(controllers, "cpu");
    int has_memory = cg_has_token(controllers, "memory");
#ifdef LT_CPU_BIND
    int has_cpuset = cg_has_token(controllers, "cpuset");
#endif

    /* cpu controller is required */
    if (!has_cpu) {
        error("cgroup v2: 'cpu' controller not found in %s. "
              "The kernel or container does not support it.",
              CGROUP_CONTROLLERS);
    }

    if (cgroups_v2_enable_controller("cpu") != 0) {
        error("cgroup v2: failed to enable 'cpu' controller — "
              "check %s permissions", CGROUP_SUBTREE_CONTROL);
    }

    /* memory is only needed for RSS monitoring. Enabling it is best-effort:
     * a container may not delegate it, and jobs must still run unmonitored. */
    if (has_memory) {
        if (cgroups_v2_enable_controller("memory") != 0)
            warning("cgroup v2: cannot enable 'memory' controller; "
                    "RSS monitoring will be unavailable");
    } else {
        warning("cgroup v2: 'memory' controller not found in %s; "
                "RSS monitoring will be unavailable", CGROUP_CONTROLLERS);
    }

#ifdef LT_CPU_BIND
    if (!has_cpuset) {
        error("cgroup v2: 'cpuset' controller not found in %s. "
              "CPU binding requires it.",
              CGROUP_CONTROLLERS);
    }

    if (cgroups_v2_enable_controller("cpuset") != 0) {
        error("cgroup v2: failed to enable 'cpuset' controller — "
              "check %s permissions", CGROUP_SUBTREE_CONTROL);
    }
#endif
}

static int cgroups_v2_cpu(const struct Job *job, int jobid, pid_t pid,
                          int cpus) {
    char path[512];
    char group[64];
    int err = 0;

    if (cpus < 1)
        cpus = 1;

    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(path, sizeof(path), CGROUP_DIR "/%s", group);
    printf("Create cgroups v2 folder at %s\n", path);

    const long long period = 100000;
    const long long quota  = (long long)cpus * period;

    /* With CPU binding the directory was already created by
     * cgroups_set_cpuset_guarded(); that is fine (EEXIST is accepted). */
    if (cg_mkdir(path) != 0) {
        return -1;
    }

    /* Attach the GPU device filter before the PID becomes visible in
     * cgroup.procs: execute.c waits for its PID there before forking the real
     * command, so no job process can open a forbidden GPU device. */
#ifdef LT_GPU
    if (gpu_cgroups_enforce_job(job, path) != 0)
        warning("Job %i: GPU cgroup device policy not applied",
                jobid);
#endif

    /* Write the CPU quota BEFORE attaching the PID. execute.c waits for the
     * PID to appear in cgroup.procs (cgroups_freeze_ok) before it forks the
     * real command, so this ordering guarantees no job process can ever run
     * outside the quota. */
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_CPU_MAX, group);
    if (cg_write(path, "%lld %lld", quota, period) != 0) {
        fprintf(stderr, "Warning: cannot set cpu.max for job %d — "
                        "running without CPU limit\n", jobid);
        err = 1;
    }

    if (pid > 0) {
        snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_PROCS, group);
        if (cg_write(path, "%d", (int)pid) != 0)
            return -1;
    }

    return err ? -1 : 0;
}

static int cgroups_v2_wait_frozen(int jobid, pid_t pid) {
    char path[512];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_EVENTS, group);

    for (int i = 0; i < 200; i++) {
        FILE *fp = fopen(path, "r");
        if (!fp) {
            return -1;
        }
        char line[256];
        int found = 0;
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "frozen ", 7) == 0 && atoi(line + 7) == 1) {
                found = 1;
                break;
            }
        }
        fclose(fp);
        if (found) {
            return 0;
        }
        usleep(50000);
    }
    fprintf(stderr, "Timeout waiting for cgroup freeze on job %d, pid %d\n",
            jobid, pid);
    return -1;
}

static int cgroups_v2_wait_thawed(int jobid, pid_t pid) {
    char path[512];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_EVENTS, group);

    for (int i = 0; i < 200; i++) {
        FILE *fp = fopen(path, "r");
        if (!fp) {
            return 0;
        }
        char line[256];
        int thawed = 0;
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "frozen ", 7) == 0 && atoi(line + 7) == 0) {
                thawed = 1;
                break;
            }
        }
        fclose(fp);
        if (thawed) {
            return 0;
        }
        usleep(50000);
    }
    fprintf(stderr, "Timeout waiting for cgroup thaw on job %d, pid %d\n",
            jobid, pid);
    return -1;
}

static int cgroups_v2_freeze(int jobid, pid_t pid) {
    char path[512];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_FREEZE, group);
    if (cg_write(path, "1") != 0) {
        return -1;
    }
    return cgroups_v2_wait_frozen(jobid, pid);
}

static int cgroups_v2_thaw(int jobid, pid_t pid) {
    char path[512];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_FREEZE, group);
    if (cg_write(path, "0") != 0) {
        return -1;
    }
    return cgroups_v2_wait_thawed(jobid, pid);
}

static int cgroups_v2_check_frozen(int jobid, pid_t pid) {
    char path[512];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_EVENTS, group);

    FILE *fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }

    char line[256];
    int frozen = -1;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "frozen ", 7) == 0) {
            frozen = atoi(line + 7);
            break;
        }
    }
    fclose(fp);
    return frozen;
}

static int cgroups_v2_cleanup(const char *group) {
    char path[512];
    char procs_path[512];

    snprintf(path, sizeof(path), CGROUP_DIR "/%s", group);
    snprintf(procs_path, sizeof(procs_path), "%s/" CGROUP_PROCS, path);

    /* Thaw first */
    {
        char freeze_path[512];
        snprintf(freeze_path, sizeof(freeze_path), "%s/" CGROUP_FREEZE, path);
        FILE *fp = fopen(freeze_path, "w");
        if (fp) {
            fprintf(fp, "0");
            fclose(fp);
        }
    }

    /* Kill remaining processes */
    for (int retry = 0; retry < 100; retry++) {
        FILE *fp = fopen(procs_path, "r");
        if (!fp) {
            break;
        }

        char line[64];
        while (fgets(line, sizeof(line), fp)) {
            pid_t p = (pid_t)atoi(line);
            if (p > 0) {
                if (kill(p, SIGKILL) != 0 && errno != ESRCH) {
                    fprintf(stderr, "Error: kill(%d) failed: %s\n", p,
                            strerror(errno));
                }
            }
        }
        fclose(fp);

        fp = fopen(procs_path, "r");
        if (!fp) break;
        int empty = (fgets(line, sizeof(line), fp) == NULL);
        fclose(fp);
        if (empty) break;

        usleep(10000);
    }

    /* Remove directory */
    for (int i = 0; i < 100; i++) {
        if (rmdir(path) == 0 || errno == ENOENT) {
            return 0;
        }
        if (errno != EBUSY) {
            fprintf(stderr, "Error: rmdir %s failed: %s\n", path, strerror(errno));
            return -1;
        }
        usleep(50000);
    }

    fprintf(stderr, "Failed to remove cgroup %s after 100 retries\n", path);
    return -1;
}

static void cgroups_v2_clean_dir(const char *cg_dir) {
    DIR *dir = opendir(cg_dir);
    if (!dir) {
        fprintf(stderr, "Error: cannot open dir %s: %s\n", cg_dir, strerror(errno));
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int jobid;
        pid_t pid;
        if (sscanf(ent->d_name, CGROUP_PATTERN, &jobid, &pid) != 2) {
            continue;
        }
        if (s_check_running_pid(pid) == 0) {
            printf("[CLEAN] dead task: %s/%s\n", cg_dir, ent->d_name);
            cgroups_v2_cleanup(ent->d_name);
        }
    }
    closedir(dir);
}

static int cgroups_v2_freeze_ok(int jobid, pid_t pid) {
    char path[512];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/" CGROUP_PROCS, group);

    FILE *fp = fopen(path, "r");
    if (!fp) {
        return 0;
    }

    char line[64];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        if ((pid_t)atoi(line) == pid) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

#else /* CGROUP_V1 */

/* ---- v1 internal ---- */

void cgroups_v1_init(void) {
    struct stat st;

    /* cpu controller: must exist and be writable */
    if (stat(CGROUP_V1_CPU_DIR, &st) != 0 || !S_ISDIR(st.st_mode)) {
        error("cgroup v1: '%s' not found — kernel or container "
              "does not support cpu controller", CGROUP_V1_CPU_DIR);
    }
    if (access(CGROUP_V1_CPU_DIR, W_OK) != 0) {
        error("cgroup v1: '%s' not writable — run as root",
              CGROUP_V1_CPU_DIR);
    }

    /* freezer controller: must exist and be writable */
    if (stat(CGROUP_V1_FREEZE_DIR, &st) != 0 || !S_ISDIR(st.st_mode)) {
        error("cgroup v1: '%s' not found — kernel or container "
              "does not support freezer controller", CGROUP_V1_FREEZE_DIR);
    }
    if (access(CGROUP_V1_FREEZE_DIR, W_OK) != 0) {
        error("cgroup v1: '%s' not writable — run as root",
              CGROUP_V1_FREEZE_DIR);
    }

#ifdef LT_CPU_BIND
    /* cpuset controller: required for CPU binding */
    if (stat(CGROUP_DIR "/cpuset", &st) != 0 || !S_ISDIR(st.st_mode)) {
        error("cgroup v1: '%s/cpuset' not found — "
              "CPU binding requires cpuset controller", CGROUP_DIR);
    }
    if (access(CGROUP_DIR "/cpuset", W_OK) != 0) {
        error("cgroup v1: '%s/cpuset' not writable — "
              "run as root", CGROUP_DIR);
    }
#endif
}

static int cgroups_v1_cpu(const struct Job *job, int jobid, pid_t pid,
                          int cpus) {
    char buf[256];
    char group[64];
    int err = 0;

    (void)job; /* GPU policy is applied in cgroups_create_job() on v1 */
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(buf, sizeof(buf), CGROUP_V1_CPU_DIR "/%s", group);
    printf("Create cgroups folder at %s\n", buf);

    char path[512];
    long period = 100000;
    long quota = (long)cpus * period;

    if (cg_mkdir(buf) != 0) {
        return -1;
    }

    snprintf(path, sizeof(path), "%s/cpu.cfs_period_us", buf);
    if (cg_write(path, "%ld", period) != 0) {
        fprintf(stderr, "Warning: cannot set cpu.cfs_period_us for job %d — "
                        "running without CPU limit\n", jobid);
        err = 1;
    }

    snprintf(path, sizeof(path), "%s/cpu.cfs_quota_us", buf);
    if (cg_write(path, "%ld", quota) != 0) {
        fprintf(stderr, "Warning: cannot set cpu.cfs_quota_us for job %d — "
                        "running without CPU limit\n", jobid);
        err = 1;
    }

    snprintf(path, sizeof(path), "%s/cgroup.procs", buf);
    if (cg_write(path, "%d", pid) != 0) {
        return -1;
    }
    return err ? -1 : 0;
}

static int cgroups_v1_freeze(int jobid, pid_t pid) {
    char buf[256];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(buf, sizeof(buf), CGROUP_V1_FREEZE_DIR "/%s/freezer.state", group);
    if (cg_write(buf, "FROZEN") != 0) {
        return -1;
    }
    return 0;
}

static int cgroups_v1_thaw(int jobid, pid_t pid) {
    char buf[256];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(buf, sizeof(buf), CGROUP_V1_FREEZE_DIR "/%s/freezer.state", group);
    if (cg_write(buf, "THAWED") != 0) {
        return -1;
    }
    return 0;
}

static int cgroups_v1_mkdir_freeze(int jobid, pid_t pid) {
    char buf[256];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(buf, sizeof(buf), CGROUP_V1_FREEZE_DIR "/%s", group);
    printf("Create cgroups freeze folder at %s\n", buf);

    char path[512];

    if (cg_mkdir(buf) != 0) {
        return -1;
    }

    snprintf(path, sizeof(path), "%s/cgroup.procs", buf);
    if (cg_write(path, "%d", pid) != 0) {
        return -1;
    }
    cgroups_v1_thaw(jobid, pid);
    return 0;
}

int cgroups_v1_freeze_ok(int jobid, pid_t pid) {
    char buf[256];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(buf, sizeof(buf), CGROUP_V1_FREEZE_DIR "/%s/freezer.state", group);
    return access(buf, F_OK) == 0;
}

static int cgroups_v1_check_frozen(int jobid, pid_t pid) {
    char buf[256];
    char state[32];
    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
    snprintf(buf, sizeof(buf), CGROUP_V1_FREEZE_DIR "/%s", group);

    char path[512];
    snprintf(path, sizeof(path), "%s/freezer.state", buf);

    if (access(path, F_OK) != 0) {
        return -1;
    }

    FILE *fp = fopen(path, "r");
    if (!fp) {
        printf("Cannot open %s\n", path);
        return -1;
    }

    if (fgets(state, sizeof(state), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    state[strcspn(state, "\n")] = '\0';

    if (strcmp(state, "FROZEN") == 0) {
        return 1;
    } else if (strcmp(state, "FREEZING") == 0) {
        return 0;
    } else {
        return -1;
    }
}

static int cgroups_v1_cleanup_freeze(const char *group) {
    char buf[256];
    snprintf(buf, sizeof(buf), CGROUP_V1_FREEZE_DIR "/%s", group);

    char freeze_state[512];
    snprintf(freeze_state, sizeof(freeze_state), "%s/freezer.state", buf);

    FILE *fp = fopen(freeze_state, "w");
    if (fp) {
        fprintf(fp, "THAWED");
        fclose(fp);
    }

    for (int i = 0; i < 100; i++) {
        if (rmdir(buf) == 0) {
            return 0;
        }

        if (errno == ENOENT) {
            return 0;
        }

        if (errno == EBUSY) {
            usleep(50000);
            continue;
        }

        fprintf(stderr, "Cannot remove cgroup %s: %s\n", buf, strerror(errno));
        return -1;
    }

    fprintf(stderr, "Failed to remove cgroup %s after 100 retries\n", buf);
    return -1;
}

static int cgroups_v1_cleanup_controller(const char *base, const char *group) {
    char path[512];
    char procs_path[512];

    snprintf(path, sizeof(path), "%s/%s", base, group);

    if (access(path, F_OK) != 0) {
        return 0;
    }

    snprintf(procs_path, sizeof(procs_path), "%s/cgroup.procs", path);

    for (int retry = 0; retry < 100; retry++) {
        FILE *fp = fopen(procs_path, "r");

        if (!fp) {
            fprintf(stderr, "Error: open %s failed: %s\n", procs_path,
                    strerror(errno));
            break;
        }

        char line[64];

        while (fgets(line, sizeof(line), fp)) {
            pid_t pid = (pid_t)atoi(line);

            if (pid <= 0) {
                continue;
            }

            if (kill(pid, SIGKILL) != 0) {
                if (errno != ESRCH) {
                    fprintf(stderr, "Error: kill(%d) failed: %s\n", pid,
                            strerror(errno));
                }
            }
        }

        fclose(fp);

        fp = fopen(procs_path, "r");

        if (!fp) {
            break;
        }

        int empty = (fgets(line, sizeof(line), fp) == NULL);

        fclose(fp);

        if (empty) {
            break;
        }

        usleep(10000);
    }

    /* Remove directory with EBUSY retry */
    for (int i = 0; i < 100; i++) {
        if (rmdir(path) == 0 || errno == ENOENT) {
            return 0;
        }
        if (errno != EBUSY) {
            fprintf(stderr, "Error: rmdir %s failed: %s\n", path, strerror(errno));
            return -1;
        }
        usleep(50000);
    }

    fprintf(stderr, "Failed to remove cgroup %s after 100 retries\n", path);
    return -1;
}

static int cgroups_v1_cleanup_cpu(const char *group) {
    return cgroups_v1_cleanup_controller(CGROUP_V1_CPU_DIR, group);
}

typedef int (*cleanup_func_t)(const char *);

static void cgroups_v1_clean_dir(const char *cg_dir, cleanup_func_t cleanup_func) {
    DIR *dir = opendir(cg_dir);
    if (!dir) {
        fprintf(stderr, "Error: cannot open dir %s: %s\n", cg_dir, strerror(errno));
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int jobid;
        pid_t pid;

        if (sscanf(ent->d_name, CGROUP_PATTERN, &jobid, &pid) != 2) {
            continue;
        }
        if (s_check_running_pid(pid) == 0) {
            printf("[CLEAN] dead task: %s%s\n", cg_dir, ent->d_name);
            cleanup_func(ent->d_name);
        }
    }

    closedir(dir);
}

#ifdef LT_CPU_BIND
static int cgroups_v1_cleanup_cpuset(const char *group) {
    char path[512];
    snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s", group);

    for (int i = 0; i < 100; i++) {
        if (rmdir(path) == 0 || errno == ENOENT) {
            return 0;
        }
        if (errno != EBUSY) {
            fprintf(stderr, "Error: rmdir %s failed: %s\n", path, strerror(errno));
            return -1;
        }
        usleep(50000);
    }
    fprintf(stderr, "Failed to remove cpuset cgroup %s after 100 retries\n", path);
    return -1;
}
#endif /* LT_CPU_BIND */

#endif /* CGROUP_V2 */

/* ================================================================
 *  Resource accounting — CPU total/user/system and RSS
 *
 *  Everything here is optional: a kernel/container without the accounting
 *  controllers simply reports "not available" instead of failing the job.
 *  The cgroup is per job (LOCALTASKER_<jobid>_<pid>), so these counters cover
 *  every process the job created: all MPI ranks, children and threads.
 * ================================================================ */

static int cg_read_int64_file(const char *path, int64_t *out)
{
    FILE *fp;
    long long v;

    if (out == NULL)
        return 0;
    fp = fopen(path, "r");
    if (fp == NULL)
        return 0;
    if (fscanf(fp, "%lld", &v) != 1) {
        fclose(fp);
        return 0;
    }
    fclose(fp);
    *out = (int64_t)v;
    return 1;
}

/* Read "<key> <integer>" from a cgroup key/value file (cpuacct.stat,
 * memory.stat, cpu.stat). */
static int cg_read_kv_int64(const char *path, const char *key, int64_t *out)
{
    FILE *fp;
    char line[512];
    size_t klen;

    if (out == NULL || key == NULL)
        return 0;
    fp = fopen(path, "r");
    if (fp == NULL)
        return 0;

    klen = strlen(key);
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, key, klen) == 0 &&
            (line[klen] == ' ' || line[klen] == '\t')) {
            long long v;
            if (sscanf(line + klen, "%lld", &v) == 1) {
                *out = (int64_t)v;
                fclose(fp);
                return 1;
            }
            break;
        }
    }
    fclose(fp);
    return 0;
}

#ifdef CGROUP_V2

/* The v2 runtime paths are covered by tools/cgroups-v2-selftest.sh (fake tree)
 * and tools/cgroups-v2-root-selftest.sh (real cgroups v2 host as root). */
static int cg_v2_acct_detected;
static int cg_v2_cpu_acct;
static int cg_v2_mem_acct;

static void cg_acct_detect(void)
{
    if (cg_v2_acct_detected)
        return;
    cg_v2_acct_detected = 1;
    cg_v2_cpu_acct = access(CGROUP_DIR "/cpu.stat", R_OK) == 0;
    cg_v2_mem_acct = access(CGROUP_DIR "/memory.stat", R_OK) == 0 ||
                     access(CGROUP_DIR "/memory.current", R_OK) == 0;
}

/* In the unified hierarchy the job directory already exists (cgroups_v2_cpu
 * created it and attached the PID), so no extra cgroup is needed for
 * accounting. */
static void cgroups_accounting_create(int jobid, pid_t pid)
{
    (void)jobid;
    (void)pid;
    cg_acct_detect();
}

static void cgroups_accounting_cleanup(const char *group)
{
    (void)group; /* removed together with the unified job cgroup */
}

static void cgroups_accounting_clean_all(void)
{
    /* Nothing separate to scan: cgroups_v2_clean_dir() covers the job dir. */
}

#else /* CGROUP_V1 */

static int cg_v1_acct_detected;
static int cg_v1_cpuacct;
static int cg_v1_cpuacct_combined;
static int cg_v1_mem;
static const char *cg_v1_cpuacct_base;

static void cg_acct_detect(void)
{
    if (cg_v1_acct_detected)
        return;
    cg_v1_acct_detected = 1;

    /* cpu and cpuacct are usually mounted separately on v1, but a combined
     * "cpu,cpuacct" mount is legal too. Detect which layout this host has. */
    if (access(CGROUP_V1_CPU_DIR "/cpuacct.usage", R_OK) == 0) {
        cg_v1_cpuacct = 1;
        cg_v1_cpuacct_combined = 1;
        cg_v1_cpuacct_base = CGROUP_V1_CPU_DIR;
    } else if (access(CGROUP_V1_CPUACCT_DIR "/cpuacct.usage", R_OK) == 0) {
        cg_v1_cpuacct = 1;
        cg_v1_cpuacct_base = CGROUP_V1_CPUACCT_DIR;
    }

    if (access(CGROUP_V1_MEMORY_DIR "/memory.stat", R_OK) == 0)
        cg_v1_mem = 1;
}

static int cgroups_v1_cleanup_cpuacct(const char *group)
{
    if (!cg_v1_cpuacct || cg_v1_cpuacct_base == NULL)
        return 0;
    return cgroups_v1_cleanup_controller(cg_v1_cpuacct_base, group);
}

static int cgroups_v1_cleanup_mem(const char *group)
{
    char path[512];

    if (!cg_v1_mem)
        return 0;
    /* A memory cgroup can stay busy on charged page cache after its tasks
     * exit. Best-effort force reclaim first; the generic remover then retries
     * rmdir on EBUSY like the other controllers. */
    snprintf(path, sizeof(path), "%s/%s/memory.force_empty",
             CGROUP_V1_MEMORY_DIR, group);
    cg_try_write(path, "1");
    return cgroups_v1_cleanup_controller(CGROUP_V1_MEMORY_DIR, group);
}

/* Create the accounting cgroups and put the job's process in them. On v1 each
 * controller is its own hierarchy: being in the cpu cgroup does not account
 * the process in cpuacct or memory. Writing the PID here happens before the
 * freezer cgroup is created, and execute.c waits for the freezer file before
 * forking the actual command, so the command and all its descendants inherit
 * membership of every controller. */
static void cgroups_accounting_create(int jobid, pid_t pid)
{
    char group[64];
    char path[512];

    /* Skipped dependency jobs report pid -1; there is nothing to account. */
    if (pid <= 0)
        return;

    cg_acct_detect();
    cg_group_name(jobid, pid, group, sizeof(group));

    if (cg_v1_cpuacct && !cg_v1_cpuacct_combined) {
        snprintf(path, sizeof(path), "%s/%s", cg_v1_cpuacct_base, group);
        if (cg_mkdir(path) == 0) {
            snprintf(path, sizeof(path), "%s/%s/cgroup.procs",
                     cg_v1_cpuacct_base, group);
            if (cg_try_write(path, "%d", (int)pid) != 0)
                warning("cpuacct: cannot attach job %d pid %d", jobid,
                        (int)pid);
        }
    }

    if (cg_v1_mem) {
        snprintf(path, sizeof(path), "%s/%s", CGROUP_V1_MEMORY_DIR, group);
        if (cg_mkdir(path) == 0) {
            snprintf(path, sizeof(path), "%s/%s/cgroup.procs",
                     CGROUP_V1_MEMORY_DIR, group);
            if (cg_try_write(path, "%d", (int)pid) != 0)
                warning("memory: cannot attach job %d pid %d", jobid, (int)pid);
        }
    }
}

static void cgroups_accounting_cleanup(const char *group)
{
    cg_acct_detect();
    if (cg_v1_cpuacct && !cg_v1_cpuacct_combined)
        cgroups_v1_cleanup_cpuacct(group);
    if (cg_v1_mem)
        cgroups_v1_cleanup_mem(group);
}

static void cgroups_accounting_clean_all(void)
{
    cg_acct_detect();
    if (cg_v1_cpuacct && !cg_v1_cpuacct_combined)
        cgroups_v1_clean_dir(cg_v1_cpuacct_base, cgroups_v1_cleanup_cpuacct);
    if (cg_v1_mem)
        cgroups_v1_clean_dir(CGROUP_V1_MEMORY_DIR, cgroups_v1_cleanup_mem);
}

#endif /* CGROUP_V2 */

int cgroups_get_cpu_usage(const struct Job *p, int64_t *user_us,
                          int64_t *sys_us, int64_t *total_us)
{
    char group[64];
    char path[512];
    int64_t user = 0, sys = 0, total = 0;

    if (p == NULL || p->pid <= 0)
        return 0;
    cg_acct_detect();
    cg_group_name(p->jobid, p->pid, group, sizeof(group));

#ifdef CGROUP_V2
    if (!cg_v2_cpu_acct)
        return 0;
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/cpu.stat", group);
    if (!cg_read_kv_int64(path, "usage_usec", &total))
        return 0;
    /* user_usec/system_usec exist on kernels >= 5.13. On older kernels only
     * usage_usec is available; report the split as zero rather than fail. */
    cg_read_kv_int64(path, "user_usec", &user);
    cg_read_kv_int64(path, "system_usec", &sys);
#else
    if (!cg_v1_cpuacct)
        return 0;

    snprintf(path, sizeof(path), "%s/%s/cpuacct.usage", cg_v1_cpuacct_base,
             group);
    if (!cg_read_int64_file(path, &total))
        return 0;
    total /= 1000; /* ns -> us */

    snprintf(path, sizeof(path), "%s/%s/cpuacct.usage_user",
             cg_v1_cpuacct_base, group);
    if (cg_read_int64_file(path, &user)) {
        user /= 1000;
    } else {
        long hz = sysconf(_SC_CLK_TCK);
        snprintf(path, sizeof(path), "%s/%s/cpuacct.stat",
                 cg_v1_cpuacct_base, group);
        if (hz > 0 && cg_read_kv_int64(path, "user", &user))
            user = user * 1000000 / hz;
        else
            user = 0;
    }
    snprintf(path, sizeof(path), "%s/%s/cpuacct.usage_sys",
             cg_v1_cpuacct_base, group);
    if (cg_read_int64_file(path, &sys)) {
        sys /= 1000;
    } else {
        long hz = sysconf(_SC_CLK_TCK);
        snprintf(path, sizeof(path), "%s/%s/cpuacct.stat",
                 cg_v1_cpuacct_base, group);
        if (hz > 0 && cg_read_kv_int64(path, "system", &sys))
            sys = sys * 1000000 / hz;
        else
            sys = 0;
    }
#endif

    if (total <= 0)
        total = user + sys;

    if (user_us) *user_us = user;
    if (sys_us) *sys_us = sys;
    if (total_us) *total_us = total;
    return 1;
}

int cgroups_get_rss_kb(const struct Job *p, int64_t *rss_kb)
{
    char group[64];
    char path[512];
    int64_t bytes = 0;

    if (p == NULL || p->pid <= 0 || rss_kb == NULL)
        return 0;
    cg_acct_detect();
    cg_group_name(p->jobid, p->pid, group, sizeof(group));

#ifdef CGROUP_V2
    if (!cg_v2_mem_acct)
        return 0;
    /* v2 has no "rss" field in memory.stat; "anon" is the anonymous-memory
     * equivalent (RSS without page cache). Fall back to memory.current, which
     * also includes cache but is still a whole-job value. */
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/memory.stat", group);
    if (!cg_read_kv_int64(path, "anon", &bytes)) {
        snprintf(path, sizeof(path), CGROUP_DIR "/%s/memory.current", group);
        if (!cg_read_int64_file(path, &bytes))
            return 0;
    }
#else
    if (!cg_v1_mem)
        return 0;
    snprintf(path, sizeof(path), "%s/%s/memory.stat", CGROUP_V1_MEMORY_DIR,
             group);
    if (!cg_read_kv_int64(path, "rss", &bytes)) {
        snprintf(path, sizeof(path), "%s/%s/memory.usage_in_bytes",
                 CGROUP_V1_MEMORY_DIR, group);
        if (!cg_read_int64_file(path, &bytes))
            return 0;
    }
#endif

    *rss_kb = bytes / 1024;
    return 1;
}

#endif /* !LT_DEBUG_BUILD */

/* ---- LocalTasker cgroup membership enumeration ---------------------------
 * Reads the job cgroup directories once and returns every process listed in
 * their cgroup.procs files. This lets the cleaner build a managed-PID set
 * from the cgroups themselves instead of probing /proc/<pid>/cgroup per pid.
 * Debug builds have no cgroups, so they report an empty set. */
#ifdef LT_DEBUG_BUILD
int cgroups_collect_members(struct CgroupMember **out, size_t *out_count) {
    (void)out;
    (void)out_count;
    if (out != NULL) *out = NULL;
    if (out_count != NULL) *out_count = 0;
    /* No cgroups exist in a debug build, so ownership cannot be determined.
     * Returning -1 (rather than an empty success) makes callers such as the
     * MPI PID Cleaner skip cleanup instead of killing every matching job. */
    return -1;
}
#else
static int cgroup_member_append(struct CgroupMember **arr, size_t *count,
                                size_t *cap, int jobid, pid_t job_pid,
                                pid_t proc_pid) {
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        struct CgroupMember *n =
            (struct CgroupMember *)realloc(*arr, ncap * sizeof(*n));
        if (n == NULL) return -1;
        *arr = n;
        *cap = ncap;
    }
    (*arr)[*count].jobid = jobid;
    (*arr)[*count].job_pid = job_pid;
    (*arr)[*count].proc_pid = proc_pid;
    (*count)++;
    return 0;
}

int cgroups_collect_members(struct CgroupMember **out, size_t *out_count) {
#ifdef CGROUP_V2
    const char *base = CGROUP_DIR;
#else
    const char *base = CGROUP_V1_CPU_DIR;
#endif
    DIR *dir;
    struct dirent *ent;
    struct CgroupMember *arr = NULL;
    size_t count = 0, cap = 0;
    int result = 0;

    *out = NULL;
    *out_count = 0;
    dir = opendir(base);
    if (dir == NULL) return -1;

    while ((ent = readdir(dir)) != NULL) {
        int jobid = 0;
        pid_t job_pid = 0;
        int consumed = 0;
        char path[512];
        FILE *fp;
        char line[128];

        if (sscanf(ent->d_name, CGROUP_PATTERN "%n", &jobid, &job_pid,
                   &consumed) != 2
            || consumed <= 0 || ent->d_name[consumed] != '\0'
            || jobid <= 0 || job_pid <= 0)
            continue;

        snprintf(path, sizeof(path), "%s/%s/cgroup.procs", base, ent->d_name);
        fp = fopen(path, "r");
        if (fp == NULL) {
            /* A cgroup removed between readdir and open is a normal race
             * with job cleanup; any other failure makes the scan unsafe. */
            if (errno == ENOENT) continue;
            result = -1;
            break;
        }
        while (fgets(line, sizeof(line), fp) != NULL) {
            char *end;
            long v;
            errno = 0;
            v = strtol(line, &end, 10);
            if (errno != 0 || end == line || v <= 0) continue;
            if (cgroup_member_append(&arr, &count, &cap, jobid, job_pid,
                                     (pid_t)v) != 0) {
                result = -1;
                break;
            }
        }
        fclose(fp);
        if (result != 0) break;
    }
    closedir(dir);
    if (result != 0) {
        free(arr);
        return -1;
    }
    *out = arr;
    *out_count = count;
    return 0;
}
#endif

/* ================================================================
 *  Public interface — dispatches to v1 or v2 via #ifdef
 * ================================================================ */

#ifdef LT_DEBUG_BUILD
/* ---- DEBUG (non-root test build): cgroups are entirely disabled ----
 *
 * Every cgroup operation needs a writable controller, i.e. root. A debug
 * build must run as an ordinary user, so all of it is a no-op here:
 *   - no cgroup is created, so nothing needs cleaning up
 *   - freeze/thaw fall back to no-ops: a paused job keeps running. Tests that
 *     need real pause semantics must use the release build as root.
 *   - cgroups_freeze_ok() reports "ready" immediately, because execute.c
 *     otherwise waits up to 5 minutes for a cgroup that will never appear.
 *   - the cpuset guard accepts everything (there is no cpuset to shrink).
 * cgroups_cpuset_covers() below is pure string logic with no kernel access,
 * so it stays compiled and testable in a debug build.
 */

int cgroups_is_frozen(const struct Job *p) { (void)p; return 0; }
int cgroups_freeze_job(const struct Job *p) { (void)p; return 0; }
int cgroups_thaw_job(const struct Job *p) { (void)p; return 0; }
void cgroups_create_job(const struct Job *p) { (void)p; }
void cgroups_clean_job(const struct Job *p) { (void)p; }
void cgroups_clean_all_finished(void) {}
int cgroups_freeze_ok(int jobid, pid_t pid) { (void)jobid; (void)pid; return 1; }

/* No cgroups in a debug build, hence no accounting: report "not available". */
int cgroups_get_cpu_usage(const struct Job *p, int64_t *user_us,
                          int64_t *sys_us, int64_t *total_us) {
  (void)p; (void)user_us; (void)sys_us; (void)total_us;
  return 0;
}
int cgroups_get_rss_kb(const struct Job *p, int64_t *rss_kb) {
  (void)p; (void)rss_kb;
  return 0;
}

/* server.c calls these at boot under #ifdef CGROUP_V2/#else; both must exist. */
void cgroups_v1_init(void) {}
void cgroups_v2_init(void) {}

#else /* !LT_DEBUG_BUILD */

int cgroups_is_frozen(const struct Job *p) {
#ifdef CGROUP_V2
    return cgroups_v2_check_frozen(p->jobid, p->pid) == 1;
#else
    return cgroups_v1_check_frozen(p->jobid, p->pid) != -1;
#endif
}

int cgroups_freeze_job(const struct Job *p) {
#ifdef LT_CPU_BIND
    cgroup_io_wait_if_busy();
#endif
#ifdef CGROUP_V2
    return cgroups_v2_freeze(p->jobid, p->pid);
#else
    if (is_sleep(p) == 0) {
        kill(p->pid, SIGCONT);
        kill_pids(p->pid, SIGCONT, NULL);
        usleep(20000);
    }
    return cgroups_v1_freeze(p->jobid, p->pid);
#endif
}

int cgroups_thaw_job(const struct Job *p) {
#ifdef LT_CPU_BIND
    cgroup_io_wait_if_busy();
#endif
#ifdef CGROUP_V2
    int ret = cgroups_v2_thaw(p->jobid, p->pid);
#else
    int ret = cgroups_v1_thaw(p->jobid, p->pid);
#endif
    kill(p->pid, SIGCONT);
    kill_pids(p->pid, SIGCONT, NULL);
    return ret;
}

void cgroups_create_job(const struct Job *p) {
    if (p->pid == 0) {
        printf("cannot set cgroups for group: missing PID\n");
        return;
    }
    int cpus = p->num_slots;
    if (cpus < 1) cpus = 1;
#ifdef CGROUP_V2
    cgroups_v2_cpu(p, p->jobid, p->pid, cpus);
    cgroups_accounting_create(p->jobid, p->pid);
#else
#ifdef LT_GPU
    /* v1 devices controller: attach the job PID to its per-job devices group
     * BEFORE creating the CPU/accounting/freezer groups. The child process is
     * still waiting for the freezer directory (cgroups_freeze_ok), so it has
     * not execed the job command yet, and a failure in any other controller
     * cannot leave the job running without the GPU device policy. */
    if (gpu_cgroups_enforce_job(p, NULL) != 0)
        warning("Job %i: GPU cgroup v1 device policy not applied", p->jobid);
#endif
    cgroups_v1_cpu(p, p->jobid, p->pid, cpus);
    /* Attach the process to cpuacct/memory before the freezer cgroup exists:
     * execute.c waits for the freezer file, so the actual command and every
     * child it forks inherit all accounting cgroups. */
    cgroups_accounting_create(p->jobid, p->pid);
    cgroups_v1_mkdir_freeze(p->jobid, p->pid);
#endif
}

void cgroups_clean_job(const struct Job *p) {
    int jobid = p->jobid;
    pid_t pid = p->pid;
    if (pid == 0) {
        printf("cannot set cgroups for group: missing PID\n");
        return;
    }
    /* Only refuse cleanup for actively RUNNING jobs.
       PAUSE (frozen) jobs are safe — the cleanup functions thaw first. */
    if (p->state == RUNNING) {
        printf("Cannot clear the cgroups for a RUNNING job[%d](PID: %d)\n",
               jobid, pid);
        return;
    }

    char group[64];
    cg_group_name(jobid, pid, group, sizeof(group));
#ifdef CGROUP_V2
    printf("clear cgroups v2: %s\n", group);
    cgroups_v2_cleanup(group);
#else
    printf("clear cgroups: %s\n", group);
    cgroups_v1_cleanup_cpu(group);
    cgroups_v1_cleanup_freeze(group);
#ifdef LT_CPU_BIND
    cgroups_v1_cleanup_cpuset(group);
#endif
#endif
    /* Accounting hierarchies are separate on v1; on v2 this is a no-op. */
    cgroups_accounting_cleanup(group);
#ifdef LT_GPU
    gpu_cgroups_cleanup_job(p);
#endif
}

void cgroups_clean_all_finished(void) {
#ifdef CGROUP_V2
    cgroups_v2_clean_dir(CGROUP_DIR);
#else
    cgroups_v1_clean_dir(CGROUP_V1_CPU_DIR, cgroups_v1_cleanup_cpu);
    cgroups_v1_clean_dir(CGROUP_V1_FREEZE_DIR, cgroups_v1_cleanup_freeze);
#endif
    /* Extra accounting hierarchies (v1); no-op on v2. */
    cgroups_accounting_clean_all();
#ifdef LT_GPU
    gpu_cgroups_cleanup_all();
#endif
}

int cgroups_freeze_ok(int jobid, pid_t pid) {
#ifdef CGROUP_V2
    return cgroups_v2_freeze_ok(jobid, pid);
#else
    return cgroups_v1_freeze_ok(jobid, pid);
#endif
}

#endif /* !LT_DEBUG_BUILD */

/* ================================================================
 *  cpuset 列表比较 — 运行中作业的 cpuset 只增不减（#20）
 *
 *  MPI 运行时在启动时读取 cpuset 决定进程绑定与拓扑视图；运行中被
 *  拿走 CPU 会让其视图失效并挂死。增加 CPU 无害，缩小必须拒绝。
 *  纯解析、无动态分配、无全局状态，便于单元测试。
 * ================================================================ */

/* 列表里的空白（含内核文件常见的尾部换行） */
static int cpuset_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* 解析一个元素（"N" 或 "N-M"），成功返回 1 并写入 [lo,hi] */
static int cpuset_parse_elem(const char **pp, int *lo, int *hi)
{
    const char *p = *pp;
    int start = 0, end = 0;

    while (cpuset_is_space(*p)) p++;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') {
        start = start * 10 + (*p - '0');
        if (start > 1000000) return 0;      /* 溢出保护 */
        p++;
    }
    end = start;
    if (*p == '-') {
        p++;
        if (*p < '0' || *p > '9') return 0;
        end = 0;
        while (*p >= '0' && *p <= '9') {
            end = end * 10 + (*p - '0');
            if (end > 1000000) return 0;
            p++;
        }
        if (end < start) return 0;
    }
    *lo = start;
    *hi = end;
    *pp = p;
    return 1;
}

/* 取下一个元素：1=取到，0=列表结束，-1=语法错误 */
static int cpuset_next(const char **cursor, int *lo, int *hi)
{
    const char *p = *cursor;

    while (cpuset_is_space(*p)) p++;
    if (*p == '\0') { *cursor = p; return 0; }
    if (!cpuset_parse_elem(&p, lo, hi)) return -1;
    while (cpuset_is_space(*p)) p++;
    if (*p == ',') p++;
    else if (*p != '\0') return -1;
    *cursor = p;
    return 1;
}

int cgroups_cpuset_covers(const char *old_list, const char *new_list)
{
    const char *cur;
    int lo = 0, hi = 0, r;

    /* 空 old → 没有可失去的（首次写入、继承的空 cpuset） */
    if (!old_list || old_list[0] == '\0')
        return 1;
    /* old 非空而 new 为空 → 会清空，不算覆盖 */
    if (!new_list || new_list[0] == '\0')
        return 0;

    /* 先校验两侧语法；任何解析失败都按"不覆盖"处理（安全侧） */
    cur = old_list;
    while ((r = cpuset_next(&cur, &lo, &hi)) == 1) ;
    if (r < 0) return 0;
    cur = new_list;
    while ((r = cpuset_next(&cur, &lo, &hi)) == 1) ;
    if (r < 0) return 0;

    /* old 的每个 id 都必须出现在 new 中 */
    cur = old_list;
    while (cpuset_next(&cur, &lo, &hi) == 1) {
        int id;
        for (id = lo; id <= hi; id++) {
            const char *ncur = new_list;
            int nlo = 0, nhi = 0;
            int found = 0;

            while (cpuset_next(&ncur, &nlo, &nhi) == 1) {
                if (id >= nlo && id <= nhi) { found = 1; break; }
            }
            if (!found) return 0;
        }
    }
    return 1;
}

/* ================================================================
 *  cgroups_set_cpuset — 将 cpu_bind 分配结果写入 cgroup cpuset
 *  v1: /sys/fs/cgroup/cpuset/LOCALTASKER_<jobid>_<pid>/cpuset.cpus
 *  v2: /sys/fs/cgroup/LOCALTASKER_<jobid>_<pid>/cpuset.cpus (统一层级)
 * ================================================================ */
#ifdef LT_CPU_BIND
int cgroups_set_cpuset(int jobid, pid_t pid, const void *valloc)
{
#ifdef LT_DEBUG_BUILD
    /* No cgroups exist in a debug build; nothing to bind. */
    (void)jobid; (void)pid; (void)valloc;
    return 0;
#else
    cgroup_io_wait_if_busy();

    const struct CpuAlloc *alloc = (const struct CpuAlloc *)valloc;

    /* 防御：分配失败时不写 cpuset（避免写空 cpuset.cpus → cgroup.procs ENOSPC） */
    if (!alloc || alloc->error || alloc->count <= 0)
        return 0;

    char *cpus_str = cpu_bind_format_cpus(alloc);
    char *mems_str = cpu_bind_format_mems(alloc);
    int written;

    if (!cpus_str) return 0;

    /* 运行中作业的 cpuset 只增不减：缩小由 guarded 写入拒绝并记诊断 */
    written = cgroups_set_cpuset_guarded(jobid, pid, cpus_str, mems_str);

    free(cpus_str);
    free(mems_str);
    return written;
#endif
}

/* 读取 cgroup 文件内容到静态缓冲区，返回指针或 NULL */
static const char *cg_read_file(const char *path){
    static char buf[4096];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return NULL;
    buf[n] = '\0';
    /* 去掉尾部换行 */
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
        buf[--n] = '\0';
    return buf;
}

/* ---- cpuset 缩小护栏 ------------------------------------------------
 * 运行中/暂停中的作业不允许被"拿走"CPU 或 NUMA 节点：MPI 运行时在启动
 * 时读取 cpuset 构建拓扑视图，运行中缩小会让视图失效并挂死。增加无害。
 * 读不到当前值（首次写入 / 新 cgroup）→ 放行。
 * 诊断每条 defrag 调用至多一条，避免刷屏。
 * ------------------------------------------------------------------ */
static int cpuset_guard_warned;

/* cgroup 里是否已经附着任务？读不到（文件不存在/空）都按"没有"处理，
 * 即首次写入、放行。 */
static int cg_has_tasks(const char *procs_path)
{
    char buf[256];
    int fd = open(procs_path, O_RDONLY);
    ssize_t n;

    if (fd < 0) return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n > 0;
}

void cgroups_cpuset_guard_reset(void)
{
    cpuset_guard_warned = 0;
}

void cgroups_cpuset_guard_warn(int jobid, const char *what,
                               const char *old_list, const char *new_list)
{
    if (cpuset_guard_warned)
        return;
    cpuset_guard_warned = 1;
    warning("cpuset guard: refusing to shrink job %i (%s: %s -> %s)",
            jobid, what, old_list, new_list);
}

int cgroups_set_cpuset_guarded(int jobid, pid_t pid,
                               const char *cpus, const char *mems)
{
    char group[64];
    char path[512];
    const char *cur;
    int have_mems = (mems != NULL && mems[0] != '\0');
    int guard_active;

#ifdef LT_DEBUG_BUILD
    /* No cgroup exists in a debug build, so there is no cpuset to write. */
    (void)jobid; (void)pid; (void)cpus; (void)mems;
    return 0;
#endif

    if (!cpus || !cpus[0])
        return 0;

    cg_group_name(jobid, pid, group, sizeof(group));

#ifdef CGROUP_V2
    snprintf(path, sizeof(path), CGROUP_DIR "/%s", group);
#else
    snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s", group);
#endif
    if (cg_mkdir(path) != 0)
        return 0;

    /* 只有已经附着任务的 cgroup 才需要护栏。首次写入时 cgroup 是新建的
     * （cpuset.cpus 为空，或尚未绑定任何进程）；此处的 "no tasks" 判据
     * 不依赖内核是否让新建 cgroup 继承父级 cpuset 值。 */
#ifdef CGROUP_V2
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/cgroup.procs", group);
#else
    snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s/cgroup.procs", group);
#endif
    guard_active = cg_has_tasks(path);

    /* 1. 先检查 cpus 与 mems 都不会缩小，再一起写 */
    if (guard_active) {
#ifdef CGROUP_V2
        snprintf(path, sizeof(path), CGROUP_DIR "/%s/cpuset.cpus", group);
#else
        snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s/cpuset.cpus", group);
#endif
        cur = cg_read_file(path);
        if (cur && !cgroups_cpuset_covers(cur, cpus)) {
            cgroups_cpuset_guard_warn(jobid, "cpuset.cpus", cur, cpus);
            return 0;
        }

        if (have_mems) {
#ifdef CGROUP_V2
            snprintf(path, sizeof(path), CGROUP_DIR "/%s/cpuset.mems", group);
#else
            snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s/cpuset.mems", group);
#endif
            cur = cg_read_file(path);
            if (cur && !cgroups_cpuset_covers(cur, mems)) {
                cgroups_cpuset_guard_warn(jobid, "cpuset.mems", cur, mems);
                return 0;
            }
        }
    }

    /* 2. 写入 */
#ifdef CGROUP_V2
    snprintf(path, sizeof(path), CGROUP_DIR "/%s/cpuset.cpus", group);
    if (cg_write(path, "%s", cpus) != 0)
        return 0;
    if (have_mems) {
        snprintf(path, sizeof(path), CGROUP_DIR "/%s/cpuset.mems", group);
        if (cg_write(path, "%s", mems) != 0)
            return 0;
    }
    /* Unified hierarchy: the PID is attached later by cgroups_v2_cpu(),
     * after cpu.max is written. Attaching it here would let execute.c's
     * cgroups_freeze_ok() wait succeed before the CPU quota exists. */
#else
    snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s/cpuset.cpus", group);
    if (cg_write(path, "%s", cpus) != 0)
        return 0;
    if (have_mems) {
        snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s/cpuset.mems", group);
        if (cg_write(path, "%s", mems) != 0)
            return 0;
    }

    /* 将 PID 写入 cgroup.procs */
    snprintf(path, sizeof(path), CGROUP_DIR "/cpuset/%s/cgroup.procs", group);
    if (cg_write(path, "%d", (int)pid) != 0)
        return 0;
#endif

    return 1;
}

/* 解析 "0,1" 格式的 mems 字符串 → primary_node + mem_nodes 位图 */
static void parse_mems(const char *str, int *primary_node, int *mem_nodes)
{
    *primary_node = -1;
    *mem_nodes = 0;
    if (!str || !*str) return;

    char copy[128];
    strncpy(copy, str, sizeof(copy) - 1);
    copy[sizeof(copy) - 1] = '\0';

    char *tok = strtok(copy, ",");
    while (tok) {
        int n = atoi(tok);
        if (n >= 0 && n < NUM_NODES) {
            *mem_nodes |= (1 << n);
            if (*primary_node < 0) *primary_node = n;
        }
        tok = strtok(NULL, ",");
    }
}

/* 清除孤儿 cgroup：将进程移回根 cgroup 后删除目录 */
static void cgroup_remove_orphan(const char *scan_dir, const char *group)
{
    char path[512];
    char procs_path[512];

    /* 读取所有 PID 并写回根 cgroup.procs（释放约束） */
    snprintf(procs_path, sizeof(procs_path), "%s/%s/cgroup.procs", scan_dir, group);
    snprintf(path, sizeof(path), "%s/cgroup.procs", scan_dir);

    FILE *fp = fopen(procs_path, "r");
    if (fp) {
        /* 把还在里面的进程全部移到父级 */
        char lprocs[512];
        snprintf(lprocs, sizeof(lprocs), "%s/cgroup.procs", scan_dir);
        char line[64];
        while (fgets(line, sizeof(line), fp)) {
            pid_t p = (pid_t)atoi(line);
            if (p > 0)
                cg_write(lprocs, "%d", (int)p);
        }
        fclose(fp);
    }

    /* 删目录 */
    snprintf(path, sizeof(path), "%s/%s", scan_dir, group);
    for (int i = 0; i < 100; i++) {
        if (rmdir(path) == 0 || errno == ENOENT) return;
        if (errno != EBUSY) {
            fprintf(stderr, "Error: rmdir %s: %s\n", path, strerror(errno));
            return;
        }
        usleep(50000);
    }
    fprintf(stderr, "Failed to remove cgroup %s after 100 retries\n", path);
}

/* 重启恢复：扫描 cgroup 目录重建 cpu_bind 状态
 *
 * 流程：
 *   1. 扫描 cgroups 下的 LOCALTASKER_<jobid>_<pid> 目录
 *   2. 对每个目录：
 *      a. pid 不存活 → 清理残留 cgroup
 *      b. pid 存活但 local-tasker 无此 job → 孤儿，删 cgroup，让系统自由调度
 *      c. pid 存活且 local-tasker 有此 job → 恢复 alloc
 *   3. 遍历 active_jobs，对有 alloc 的 job 统一写 cpuset.cpus（确保一致）
 */
void cgroups_restore_all_cpu_bind(void)
{
#ifdef LT_DEBUG_BUILD
    /* Debug builds never own cgroups. Scanning /sys/fs/cgroup here would see
     * (and try to clean) the production root server's job cgroups. */
    return;
#endif
    /* 重启恢复不受 --no-bind 影响：已有 cgroup 中的 binding 需要重建 */

    const char *scan_dir;
#ifdef CGROUP_V2
    scan_dir = CGROUP_DIR;           /* /sys/fs/cgroup/ — 统一层级 */
#else
    scan_dir = CGROUP_DIR "/cpuset";  /* v1 独立 cpuset 层级 */
#endif

    DIR *dir = opendir(scan_dir);
    if (!dir) {
        fprintf(stderr, "Warning: cannot open %s for cpu_bind restore\n", scan_dir);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int jobid;
        pid_t pid;

        if (sscanf(ent->d_name, CGROUP_PATTERN, &jobid, &pid) != 2)
            continue;
        if (pid <= 0) continue;

        /* 检查 pid 是否存活 */
        int pid_alive = (kill(pid, 0) == 0 || errno == EPERM);

        /* 查找 local-tasker 中是否有该 job */
        struct Job *p = findjob(jobid);

        if (!pid_alive) {
            /* 进程已死 → 清理残留 cgroup */
            printf("[RESTORE] cleanup stale cgroup %s (PID %d dead)\n",
                   ent->d_name, pid);
            cgroup_remove_orphan(scan_dir, ent->d_name);

        } else if (!p) {
            /* pid 存活但 local-tasker 不管理此 job → 孤儿，删 cgroup 让系统接管 */
            printf("[RESTORE] orphan cgroup %s (no local-tasker job %d), releasing PID %d\n",
                   ent->d_name, jobid, pid);
            cgroup_remove_orphan(scan_dir, ent->d_name);

        } else if (p->state == RUNNING || p->state == PAUSE) {
            /* local-tasker 管理的活跃 job → 恢复 alloc */
            char path[512];
            const char *content;

            snprintf(path, sizeof(path), "%s/%s/cpuset.cpus", scan_dir, ent->d_name);
            content = cg_read_file(path);
            if (!content) {
                printf("[RESTORE] %s: no cpuset.cpus, skip\n", ent->d_name);
                continue;
            }

            int cpus[MAX_OS_CPU];
            int count = cpu_bind_parse_cpuset(content, cpus, MAX_OS_CPU);
            if (count <= 0) continue;

            /* 读取 mems */
            int mem_nodes = 0, primary_node = -1;
            snprintf(path, sizeof(path), "%s/%s/cpuset.mems", scan_dir, ent->d_name);
            content = cg_read_file(path);
            if (content)
                parse_mems(content, &primary_node, &mem_nodes);

            p->cpu_alloc = cpu_bind_claim(p->jobid, cpus, count,
                                           mem_nodes, primary_node);
            if (p->cpu_alloc) {
                printf("[RESTORE] job %d: restored %d CPUs, mem=0x%x\n",
                       p->jobid, count, mem_nodes);
            }
        }
        /* 其他状态（QUEUED/FINISHED 等）— cgroup 不应该存在，忽略 */
    }
    closedir(dir);

    /* 统一写回 cpuset.cpus：遍历所有 active_jobs，确保 cgroup 一致 */
    size_t n = vec_size(&active_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if ((p->state != RUNNING && p->state != PAUSE) || !p->cpu_alloc)
            continue;
        if (p->pid <= 0) continue;

        printf("[RESTORE] set cpu for job %d (PID %d)\n", p->jobid, p->pid);
        cgroups_set_cpuset(p->jobid, p->pid, p->cpu_alloc);
    }
}
#endif /* LT_CPU_BIND */
