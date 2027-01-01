/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef JOB_H
#define JOB_H

#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>
#include "vec.h"
#include "worktree.h"
#include "gpu.h"

struct Msg;

enum Jobstate {
  QUEUED,
  RUNNING,
  ABNORMAL,
  PAUSE,
  FINISHED,
  SKIPPED,
  HOLDING_CLIENT,
  WAIT,
  DELINK,
  LOCKED,
};

struct Result {
  int errorlevel;
  int died_by_signal;
  int signal;
  time_t user_sec;
  time_t system_sec;
  time_t real_sec;
  int skipped;
};

struct Procinfo {
  char *ptr;
  int nchars;
  int allocchars;
  time_t enqueue_time;
  time_t start_time;
  time_t end_time;
  time_t pause_time;
  time_t pause_duration;
  time_t boot_time;
};

/* Resource usage of one job. CPU times come from the job's cgroup
 * (cpuacct on v1, cpu.stat on v2), so they cover every process of the job:
 * all MPI ranks, grandchildren and threads. RSS is sampled at a low frequency
 * from the same cgroup (memory controller), so it also covers the whole job.
 *
 * All CPU/wall values are microseconds, all RSS/VIRT values are KiB. The
 * *_valid flags distinguish "not measured" (0) from a real zero (1). rss_sum_kb
 * is kept so the average is always sum/samples of the data actually collected;
 * virt_kb is only the main PID's VmSize (the cgroup has no VIRT counter);
 * rss_last_sample is runtime-only and is not persisted. */
struct ResourceStats {
  int64_t cpu_user_us;
  int64_t cpu_sys_us;
  int64_t cpu_total_us;
  int64_t wall_us;
  int64_t rss_cur_kb;
  int64_t rss_sum_kb;
  int64_t rss_peak_kb;
  int64_t rss_samples;
  int64_t virt_kb;
  time_t rss_last_sample;
  int cpu_valid;
  int rss_valid;
  int virt_valid;
};

struct Job {
  int jobid;
  char *command;
  char *work_dir;
  int command_strip;
  enum Jobstate state;
  struct Result result;
  char *output_filename;
  int store_output;
  pid_t pid;
  struct User *user;
  int64_t wall_time;
  int64_t schedule_time;
  int should_keep_finished;
  int *depend_on;
  int depend_on_size;
  int *notify_errorlevel_to;
  int notify_errorlevel_to_size;
  int dependency_errorlevel;
  char *label;
  /* Opaque work-tree permission tag (--work-tree). NULL/empty = untagged,
   * which keeps the historical "no extra permission needed" behaviour. The
   * value is never shown to users; the list only marks tagged jobs with '#'. */
  char *work_tree;
  struct Procinfo info;
  struct ResourceStats resource;
  int num_slots;
  int num_allocated;
  int no_cpu_binding;
  int client_socket;
  /* 0=HEALTH_UNCHECKED, 1=HEALTH_NORMAL, 2=HEALTH_ABNORMAL */
  int health_state;
#ifdef LT_CPU_BIND
  void *cpu_alloc;              /* struct CpuAlloc * 由 cpu_bind 管理 */
#endif
#ifdef LT_GPU
  struct GpuJob *gpu;           /* GPU request/assignment/usage, NULL for CPU jobs */
#endif
};

enum ExitCodes {
  EXITCODE_OK = 0,
  EXITCODE_UNKNOWN_ERROR = -1,
  EXITCODE_QUEUE_FULL = 2,
};

enum { DEFAULT_MAXFINISHED = 1000 };

/* Exported globals from jobs.c */
extern vec_t active_jobs;
extern vec_t finished_jobs;
extern int busy_slots;
extern int max_slots;
extern int jobids;
extern char buff[256];
extern int max_jobs;
extern struct User *user_locker;
extern time_t locker_time;
extern time_t sstmp_skip_sec;

/* Job queue operations */
void init_jobs(void);
void destroy_jobs(void);
struct Job *findjob(int jobid);
int findjob_idx(int jobid);
struct Job *get_job(int jobid);
struct Job *find_finished_job(int jobid);
const char *jstate2string(enum Jobstate s);
/* 1 = the job ended with a non-zero exit status, a signal, or by signal. */
int job_result_failed(const struct Job *p);
/* User-facing state name: a failed FINISHED job is shown as "failed".
 * jstate2string() stays the pure enum -> string mapping. */
const char *jstate2string_user(const struct Job *p);
/* Same, for callers that only have the enum plus the exit status. */
const char *jstate2string_user_ex(enum Jobstate state, int failed);
/* The command string as shown to users: NULL-safe, with command_strip skipped.
 * A job that failed early in s_newjob(), or one restored from a DB row whose
 * command was stored as "(null)", can have command == NULL; callers must not
 * do strlen(p->command) or p->command + p->command_strip directly. */
const char *job_command_shown(const struct Job *p);
int job_is_running(int jobid);
int job_is_holding_client(int jobid);
/* 1 = the dependency is satisfied (terminal FINISHED/SKIPPED, or gone) */
int job_dependency_satisfied(int jobid);
/* 1 = wall-time limit exceeded; a limit <= 0 never trips */
int job_exceeded_walltime(time_t work, int64_t wall);
/* returns >= 1 (a job always occupies at least one slot) */
int normalize_num_slots(int requested);
int wake_hold_client(void);
int next_run_job(void);
void s_init_jobids(int i);
void s_set_jobids(int i);
int s_newjob(int s, struct Msg *m, struct User *user);
void s_delete_job(int jobid);
void job_finished(const struct Result *result, int jobid);
void s_mark_job_running(int jobid);
void s_clear_finished(struct User *user, const struct WorkTreeAuth *auth);
void s_clear_finished_jobs(int s, struct User *user, int confirm,
                           int clear_tagged);
void s_process_runjob_ok(int jobid, char *oname, int pid);
void s_send_runjob(int s, int jobid);
void s_send_newjob_ok(int socket, int jobid);
void s_set_max_slots(int s, int new_max_slots);
void s_reset_slots(int s, int new_max_slots);
void s_get_max_slots(int s);
void s_kill_all_jobs(int s, struct User *user,
                     const struct WorkTreeAuth *auth);
void s_count_running_jobs(int s, struct User *user,
                          const struct WorkTreeAuth *auth);
void s_check_holdon(void);

void s_check_running_health(void);
int s_check_running_pid(pid_t pid);
void s_read_sqlite(void);
int s_find_pid(pid_t target_pid, int deep_search);
int s_update_slots_usage(void);
void s_check_timeouts_periodic(void);
void s_cleanup_orphan_queued(void);
void s_relegate_job(struct Job *p);
void send_list_line(int s, const char *str);
void notify_errorlevel(struct Job *p);
void dump_jobs_struct(FILE *out);
void dump_notifies_struct(FILE *out);
void joblist_dump(int fd);
int safe_pause_job(struct Job *p);
void destroy_job(struct Job *p);
void destroy_finished_job(struct Job *j);
void pause_job_config(struct Job *p);
void rerun_job_config(struct Job *p);
void free_cores(struct Job *p);
int config_running(struct Job *p);

#endif /* JOB_H */
