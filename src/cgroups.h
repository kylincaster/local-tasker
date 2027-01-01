/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef CGROUPS_H
#define CGROUPS_H

#include "jobs.h"

/* Root of the cgroup filesystem. Production builds always use the kernel's
 * fixed mount point; the test harness may override it at compile time to run
 * the real v2 code paths against a temporary fake tree without root. */
#ifndef LT_CGROUP_ROOT
#define LT_CGROUP_ROOT "/sys/fs/cgroup"
#endif

/* Naming pattern of a per-job cgroup: LOCALTASKER_<jobid>_<pid>.
   Single source of truth: cgroups.c, cpu_bind.c and the client stubs all
   use this macro instead of writing the literal out again. */
#define CGROUP_PATTERN "LOCALTASKER_%d_%d"

void cgroups_create_job(const struct Job *p);
void cgroups_clean_job(const struct Job *p);
void cgroups_clean_all_finished(void);
int cgroups_thaw_job(const struct Job *p);
int cgroups_freeze_job(const struct Job *p);
int cgroups_is_frozen(const struct Job *p);

int cgroups_v1_freeze_ok(int jobid, pid_t pid);
int cgroups_freeze_ok(int jobid, pid_t pid);

#ifdef CGROUP_V2
void cgroups_v2_init(void);
#endif
void cgroups_v1_init(void);

/* ---- resource accounting ------------------------------------------------
 * CPU time and RSS of the whole job (every process in its cgroup, so all MPI
 * ranks and children). Values are read from cpuacct.cpuacct.usage /
 * cpuacct.stat on v1, cpu.stat on v2; RSS from memory.stat (v1: "rss" field,
 * v2: "anon") with memory.usage_in_bytes / memory.current as fallback.
 *
 * Both return 1 on success, 0 when the controller or cgroup is unavailable.
 * A monitor must degrade gracefully, so failure is never fatal. */
int cgroups_get_cpu_usage(const struct Job *p, int64_t *user_us,
                          int64_t *sys_us, int64_t *total_us);
int cgroups_get_rss_kb(const struct Job *p, int64_t *rss_kb);

/* Returns 1 if new_list contains every CPU/node id of old_list, so switching
 * from old_list to new_list cannot take anything away. NULL/empty old_list
 * means "nothing to lose" -> 1. Parse failures -> 0 (safe: refuse). */
int cgroups_cpuset_covers(const char *old_list, const char *new_list);

/* One process member of a LocalTasker job cgroup. A job may have many
 * processes (all MPI ranks/children); cgroup.procs lists every process in
 * the cgroup. Used by the MPI PID Cleaner to enumerate managed processes by
 * scanning cgroups once instead of reading /proc/<pid>/cgroup per pid. */
struct CgroupMember {
  int jobid;
  pid_t job_pid;   /* PID encoded in LOCALTASKER_<jobid>_<pid> */
  pid_t proc_pid;  /* one process currently in that cgroup */
};

/* Collect every process listed in LOCALTASKER_<jobid>_<pid>/cgroup.procs
 * under the CPU hierarchy (v1) or unified hierarchy (v2). Returns 0 on
 * success (out may be NULL/0 when there are no job cgroups), -1 when the
 * cgroup tree itself cannot be read or a matching cgroup's cgroup.procs
 * fails with something other than ENOENT (caller must then skip cleanup to
 * avoid misclassifying managed processes as orphans). */
int cgroups_collect_members(struct CgroupMember **out, size_t *out_count);

#ifdef LT_CPU_BIND
/* Returns 1 when the cpuset was written, 0 when refused by the shrink guard
 * (the caller must then not keep the new allocation booked anywhere else). */
int cgroups_set_cpuset(int jobid, pid_t pid, const void *alloc);
/* Guarded cpuset write: refuses (and logs once) any write that would shrink
 * the job's current cpuset.cpus / cpuset.mems. Returns 1 when written (or when
 * there was nothing to lose), 0 when refused. Must not be called while holding
 * the cgroup I/O lock (the I/O thread calls it directly). */
int cgroups_set_cpuset_guarded(int jobid, pid_t pid, const char *cpus,
                               const char *mems);
/* Diagnostics suppression is scoped to one defrag run. */
void cgroups_cpuset_guard_reset(void);
/* Log one "refusing to shrink" diagnostic; at most one per defrag run. */
void cgroups_cpuset_guard_warn(int jobid, const char *what,
                               const char *old_list, const char *new_list);
void cgroups_restore_all_cpu_bind(void);
#endif

#endif /* CGROUPS_H */
