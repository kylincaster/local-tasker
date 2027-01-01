/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#include "cjson/cJSON.h"

#include "defaults.h"
#include "config.h"
#include "main.h"
#include "user.h"
#include "vec.h"
#include "jobs.h"
#include "server.h"
#include "sqlite.h"
#include "runtime_limit.h"
#include "cgroups.h"
#include "resource.h"
#include "info.h"
#include "list.h"
#include "utils.h"
#include "notify.h"
#include "error.h"
#include "server_env.h"
#ifdef LT_CPU_BIND
#include "cpu_bind.h"
#endif
#ifdef LT_GPU
#include "gpu.h"
#endif

/* The list will access them */
int busy_slots = 0;
int max_slots = 1;

/* Server globals */
int jobsort_flag;
struct User *user_locker = NULL;
time_t locker_time;

/* Globals — dynamic arrays replacing linked lists */
vec_t active_jobs;    /* QUEUED, RUNNING, PAUSE, etc. */
vec_t finished_jobs;  /* FINISHED, SKIPPED */
int jobids = 1000;
/* This is used for dependencies from jobs
 * already out of the queue */
static int last_errorlevel = 0; /* Before the first job, let's consider
                                   a good previous result */
/* We need this to handle well "-d" after a "-nf" run */
static int last_finished_jobid;

char buff[256];
/* server will access them */
int max_jobs;

void init_jobs(void) {
    vec_init(&active_jobs);
    vec_init(&finished_jobs);
}

void destroy_jobs(void) {
    vec_destroy(&active_jobs);
    vec_destroy(&finished_jobs);
}

struct Job *get_job(int jobid);
int safe_pause_job(struct Job *p);

/* Return index in active_jobs, or -1 */
int findjob_idx(int jobid) {
    for (size_t i = 0; i < vec_size(&active_jobs); i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->jobid == jobid) return (int)i;
    }
    return -1;
}

/* Return index in finished_jobs, or -1 */
int find_finished_idx(int jobid) {
    for (size_t i = 0; i < vec_size(&finished_jobs); i++) {
        struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
        if (p->jobid == jobid) return (int)i;
    }
    return -1;
}

void notify_errorlevel(struct Job *p);

/* Startup init: validate against existing tables, write, set memory. */
void s_init_jobids(int i) {
    int actual = init_jobids_DB(i);
    jobids = (actual > 0) ? actual : ((i > 0) ? i : 1000);
}

/* Runtime: set jobid from client (e.g. local-tasker -S), simple write. */
void s_set_jobids(int i) {
    jobids = i;
    set_jobids_DB(i);
}

#ifdef LT_GPU
/* Persist the GPU state of a job (state/assignment/usage) into the separate
 * GpuJobs table. Safe for CPU jobs (p->gpu == NULL): it does nothing. */
static void s_gpu_sync(struct Job *p) {
    if (p != NULL && p->gpu != NULL)
        gpu_db_upsert(p);
}

/* Return 1 when p carries a GPU request/assignment. */
static int s_job_is_gpu(const struct Job *p) {
    return p != NULL && p->gpu != NULL && p->gpu->is_gpu;
}

/* Send a user-facing rejection line: always starts with "Error: " and ends
 * with a newline, without doubling a prefix the reason may already carry. */
static void send_gpu_error(int s, const char *reason) {
    const char *msg = (reason != NULL && reason[0] != '\0')
                          ? reason
                          : "invalid GPU request";
    size_t len = strlen(msg);
    int has_nl = (len > 0 && msg[len - 1] == '\n');
    if (strncmp(msg, "Error:", 6) == 0)
        snprintf(buff, sizeof(buff), "%s%s", msg, has_nl ? "" : "\n");
    else
        snprintf(buff, sizeof(buff), "Error: %s%s", msg, has_nl ? "" : "\n");
    send_list_line(s, buff);
}
#endif

void destroy_job(struct Job *p) {
    if (p != NULL) {
#ifdef LT_GPU
        if (p->gpu != NULL)
            gpu_job_free(p);
#endif
        free(p->notify_errorlevel_to);
        free(p->command);
        free(p->work_dir);
        free(p->output_filename);
        pinfo_free(&p->info);
        free(p->depend_on);
        free(p->label);
        free(p->work_tree);
        free(p);
    }
}

void pause_job_config(struct Job* p) {
    if (p->info.pause_time == 0) {
        p->info.pause_time = get_monotonic_sec();
        // printf("set pause_time at %ld\n", p->info.pause_time);
        update_field_int64("Jobs", p->jobid, "pause_time", p->info.pause_time);
    }
}

void rerun_job_config(struct Job* p) {
    if (p->info.pause_time != 0) {
        p->info.pause_duration += get_monotonic_sec() - p->info.pause_time;
        update_field_int64("Jobs", p->jobid, "pause_duration", p->info.pause_duration);

        p->info.pause_time = 0;
        update_field_int64("Jobs", p->jobid, "pause_time", p->info.pause_time);
    }
}

void free_cores(struct Job *p) {
    if (p == NULL || p->num_allocated == 0) {
        return;
    }
    p->user->busy -= p->num_slots;
    busy_slots -= p->num_slots;
    p->num_allocated = 0;
    // p->user->queue--;
    p->user->jobs--;
}

int config_running(struct Job *p) {
    if (p == NULL || (p->state != PAUSE && p->state != QUEUED)) {
        return 1;
    }
    printf("config running %d, is_sleep %d\n", p->jobid, is_sleep(p));
    if (is_sleep(p) == 1) {
        cgroups_thaw_job(p);
    }

    // printf("Start job[%d]: PID: %d\n", p->jobid, p->pid);
    p->user->busy += p->num_slots;
    busy_slots += p->num_slots;
    p->num_allocated = p->num_slots;
    p->user->jobs++;
    p->state = RUNNING;
    p->wall_time = i64abs(p->wall_time);
    update_field_int64("Jobs", p->jobid, "wall_time", p->wall_time);
    rerun_job_config(p);
#ifdef LT_CPU_BIND
    /* PAUSE -> RUNNING: re-allocate CPU binding if it was freed on pause.
       Only for jobs that already have a PID (was RUNNING before PAUSE),
       not for QUEUED jobs where allocation happens later in s_process_runjob_ok. */
    if (p->pid != 0 && p->cpu_alloc == NULL && cpu_bind_enabled() && !p->no_cpu_binding
        && p->num_allocated > 0) {
        p->cpu_alloc = cpu_bind_alloc_init(p->jobid, p->num_allocated);
        if (p->cpu_alloc) {
            cpu_bind_alloc((struct CpuAlloc *)p->cpu_alloc, p->num_allocated);
            struct CpuAlloc *ca = (struct CpuAlloc *)p->cpu_alloc;
            if (ca->error == 0 && ca->count > 0) {
                /* 暂停期间旧的 cpuset 仍留在 cgroup 里；若新分配会拿走 CPU，
                 * 护栏会拒绝写入。此时释放本次分配，让作业以旧 cpuset 无绑定
                 * 地恢复运行 —— 记账与内核状态保持一致（不出现"账上迁走、
                 * 实际还在旧 CPU 上跑"）。 */
                if (!cgroups_set_cpuset(p->jobid, p->pid, p->cpu_alloc)) {
                    warning("Job %i: cpuset kept unchanged by the shrink guard; "
                            "resuming without CPU binding", p->jobid);
                    cpu_bind_free(ca);
                    p->cpu_alloc = NULL;
                }
            } else {
                cpu_bind_free(ca);
                p->cpu_alloc = NULL;
            }
        }
    }
#endif
#ifdef LT_GPU
    /* GPU allocation/accounting survives PAUSE; a QUEUED GPU job was already
     * allocated by next_run_job() before s_mark_job_running(). Only persist
     * the state transition here, never allocate/release GPU accounting. */
    s_gpu_sync(p);
#endif
    check_notify_list(p->jobid);
    return 0;
}

/* Serialize a job and add it to the JSON array. Returns 1 for success, 0 for
 * failure. */
void send_list_line(int s, char const *str) {
    struct Msg m = default_msg();

    /* Message */
    m.type = LIST_LINE;
    m.u.size = strlen(str) + 1;

    send_msg(s, &m);

    /* Send the line */
    send_bytes(s, str, m.u.size);
}

struct Job *findjob(int jobid) {
    int idx = findjob_idx(jobid);
    return (idx >= 0) ? (struct Job *)vec_get(&active_jobs, (size_t)idx) : NULL;
}

/* Relegate a job to "requeue" state: pause it, set negative wall_time (timeout
   cooldown), mark PAUSE. Used by both automatic timeout and --requeue command. */
void s_relegate_job(struct Job *p) {
    int was_running = (p->state == RUNNING);
    if (was_running)
        safe_pause_job(p);
    p->wall_time = -i64abs(p->wall_time) - 86400; // plus 24 hrs
    update_field_int64("Jobs", p->jobid, "wall_time", p->wall_time);
    p->state = PAUSE;
    /* A RUNNING job is not part of user->queue; the moment it becomes PAUSE,
     * next_run_job()'s per-user gate (`USER(uid)->queue == 0`) must see it.
     * free_cores() already adjusted busy/jobs, so only queue is missing.
     * A job that was already PAUSE is already counted: don't double-add. */
    if (was_running && p->user != NULL)
        p->user->queue++;
#ifdef LT_GPU
    /* GPU jobs normally never reach here (automatic requeue is disabled and
     * manual requeue is rejected); if they do, pausing must keep the GPU
     * reservation, only sync the new PAUSE state. */
    s_gpu_sync(p);
#endif
    check_notify_list(p->jobid);
}

/* A dependency is satisfied only when it reached a terminal state
 * (FINISHED / SKIPPED) or when it is gone entirely (purged from the finished
 * list, removed, or never existed). Every other state — QUEUED, RUNNING,
 * PAUSE, LOCKED, WAIT, DELINK, HOLDING_CLIENT, ABNORMAL — means "not done
 * yet": pausing or requeueing a dependency must keep its dependents waiting.
 * This is what makes `local-tasker --pause A` / `local-tasker --requeue A` stop `local-tasker -D A ...`. */
int job_dependency_satisfied(int jobid) {
    struct Job *dep = get_job(jobid);
    if (dep == NULL) return 1;
    return (dep->state == FINISHED || dep->state == SKIPPED);
}

/* 1 means the wall-time limit has been exceeded. A limit <= 0 (unset or the
 * negative "requeue cooldown" encoding) disables the check. The limit trips
 * strictly after `wall` seconds of work; together with the one-second server
 * scan this lets `--wtime 2s` stop a 10s job after ~3 seconds. The old
 * unconditional "< 3 seconds" floor made `--wtime 1s`/`--wtime 2s` no-ops. */
int job_exceeded_walltime(time_t work, int64_t wall) {
    if (wall <= 0) return 0;
    return work > wall;
}

/* A job always occupies at least one slot. `-N 0` (and negative values from
 * older clients) would otherwise bypass the per-user slot quota, because a
 * zero-slot job never satisfies the `busy + n > max` admission checks. */
int normalize_num_slots(int requested) {
    return requested > 0 ? requested : 1;
}

static int check_timeout(struct Job *p) {
    // printf("check job %d\n", p->jobid);
#ifdef LT_GPU
    /* GPU jobs do not take part in automatic pause/requeue and ignore the
     * default wall-time cap. Manual pause/resume still works. */
    if (s_job_is_gpu(p))
        return 0;
#endif
    if (p->pid == 0) {
        return 0;
    }

    /* Pass wall_time with its sign: a negative value encodes the "requeue
     * cooldown" and must never trip the timeout again (job_exceeded_walltime
     * treats a non-positive limit as disabled). Only the log line shows the
     * magnitude. */
    time_t work_time = get_work_time_by_job(p);
    if (!job_exceeded_walltime(work_time, p->wall_time)) {
        return 0;
    }

    printf("Job[%d|pid:%d] is time-out %ld sec (limit %ld)\n", p->jobid, p->pid, work_time, i64abs(p->wall_time));
    s_relegate_job(p);
    return 1; // time-out
}

/* Scan RUNNING jobs and relegate every job past its wall-time. Only state is
 * touched (-> PAUSE), so calling this repeatedly is safe: the next scan looks
 * only at RUNNING jobs and will not pause the same job twice.
 * Returns the number of jobs that timed out during this call. */
static int s_check_timeout(void) {
    /* Collect timed-out jobs: iterate backwards so removals don't shift later indices */
    size_t n = vec_size(&active_jobs);
    vec_t timed_out;
    vec_init(&timed_out);

    for (size_t i = n; i > 0; i--) {
        size_t idx = i - 1;
        struct Job *p = (struct Job *)vec_get(&active_jobs, idx);
        if (p->state == RUNNING && check_timeout(p)) {
            vec_remove(&active_jobs, idx);
            vec_push(&timed_out, p);
        }
    }

    /* Push timed-out jobs to the back. s_relegate_job() has already moved
     * each of them from RUNNING to PAUSE and adjusted the owner's queue
     * counter, so no extra accounting is needed here. */
    size_t tn = vec_size(&timed_out);
    for (size_t i = 0; i < tn; i++) {
        struct Job *p = (struct Job *)vec_get(&timed_out, i);
        vec_push(&active_jobs, p);
        movebottom_DB(p->jobid);
    }

    int had_timeout = (int)tn;
    vec_destroy(&timed_out);
    return had_timeout;
}

/* Lightweight periodic wall-time scan for the server's one-second loop.
 * Unlike s_update_slots_usage() it does not recompute per-user slot counters
 * or reap dead PIDs; it only walks active_jobs and relegates timed-out RUNNING
 * jobs. The caller is expected to follow with next_run_job() (server_loop does
 * so on the very next line) so the freed slots are reused immediately.
 * Without this scan, timeouts were only evaluated when a client happened to
 * hit a path that runs s_update_slots_usage() (e.g. `local-tasker -l`), so a job with
 * nobody watching it ran to completion. */
void s_check_timeouts_periodic(void) {
    s_check_timeout();
}

/* Forward declaration */
static int count_child_pids(pid_t parent_pid);

/* Health check for RUNNING jobs.
   Checks jobs that have been RUNNING for ≥300 seconds and are HEALTH_UNCHECKED.
   Both of these conditions together indicate an unhealthy job:
     1) output log file exists but is empty (stat size == 0)
     2) no child processes (only the shell waiting)
   Either one alone is normal (e.g. a job that has not produced output yet).
   Both → HEALTH_ABNORMAL, free cores & CPU binding.
   Otherwise → HEALTH_NORMAL (skip on future checks).
   Does NOT freeze cgroup — local-tasker -k must keep working as usual. */
void s_check_running_health(void) {
    size_t n = vec_size(&active_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);

        /* Only check RUNNING, UNCHECKED jobs with a real PID */
        if (p->state != RUNNING) continue;
        if (p->health_state != 0) continue;  /* 0 = HEALTH_UNCHECKED */
        if (p->pid <= 0) continue;

        /* Must have been running for at least 5 minutes (300 seconds) */
        time_t elapsed = get_monotonic_sec() - p->info.start_time;
        if (elapsed < 300) continue;

        int abnormal = 0;

        /* Conditions: output file empty AND no child processes — both required */
        if (!abnormal) {
            int output_empty = 0;
            int no_children = 0;

            if (p->output_filename != NULL && p->output_filename[0] != '\0') {
                struct stat st;
                if (stat(p->output_filename, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0) {
                    output_empty = 1;
                }
            }

            if (count_child_pids(p->pid) == 0) {
                no_children = 1;
            }

            if (output_empty && no_children) {
                printf("Job[%d] health ABNORMAL: output empty + no child processes (pid=%d)\n",
                       p->jobid, p->pid);
                abnormal = 1;
            }
        }

        if (abnormal) {
            p->state = ABNORMAL;
            /* Free slots so new jobs can dispatch */
            if (p->num_allocated != 0) {
                free_cores(p);
            }
#ifdef LT_CPU_BIND
            /* Free CPU binding if allocated */
            if (p->cpu_alloc) {
                cpu_bind_free((struct CpuAlloc *)p->cpu_alloc);
                p->cpu_alloc = NULL;
            }
            if (cpu_bind_defrag_enabled())
                cpu_bind_defrag_start();
#endif
            printf("Job[%d] -> ABNORMAL (slots freed)\n", p->jobid);
#ifdef LT_GPU
            /* The process may still be alive: keep its GPU reservation and
             * only persist the new ABNORMAL state. A dead PID is reaped via
             * job_finished(), which releases the GPU accounting. */
            if (p->gpu != NULL)
                gpu_db_upsert(p);
#endif
            check_notify_list(p->jobid);
        } else {
            p->health_state = 1;  /* HEALTH_NORMAL */
            printf("Job[%d] -> HEALTH_NORMAL\n", p->jobid);
        }
    }
}

int s_update_slots_usage() {
    int timeouts = s_check_timeout();

    /* Clean up dead jobs: backwards scan so removals are safe */
    {
        size_t n = vec_size(&active_jobs);
        for (size_t i = n; i > 0; i--) {
            struct Job *p = (struct Job *)vec_get(&active_jobs, i - 1);
            if ((p->state == RUNNING || p->state == PAUSE || p->state == ABNORMAL)
                && p->pid > 0 && s_check_running_pid(p->pid) == 0) {
                /* A short-lived child can exit before its client has sent
                 * ENDJOB. If the owning client is still connected, leave the
                 * job alone: the client (or disconnect cleanup) will finish it.
                 * Without this check the reaper marks the job -1/SIGKILL, and
                 * the later ENDJOB calls job_finished() on a removed job. */
                if (server_has_client_for_job(p->jobid)) {
                    printf("dead job %d (pid=%d, state=%s) has a live client -> deferred\n",
                           p->jobid, p->pid, jstate2string(p->state));
                    continue;
                }
                printf("dead job %d (pid=%d, state=%s) -> finished\n",
                       p->jobid, p->pid, jstate2string(p->state));
                struct Result r = default_result();
                r.errorlevel = -1;
                r.died_by_signal = 1;
                r.signal = SIGKILL;
                r.real_sec = get_work_time_by_job(p);
                /* job_finished() moves p to finished_jobs (or destroys it when
                 * the finished list is full), so p must not be dereferenced
                 * afterwards. Keep the id we still need. */
                {
                    int dead_jobid = p->jobid;
                    job_finished(&r, dead_jobid);
                }
            }
        }
    }

    int slots_usage = 0;
    for (int i = 0; i < vec_size(&users_vec); i++)
        USER(i)->busy = USER(i)->jobs = USER(i)->queue = 0;

    size_t n = vec_size(&active_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state == RUNNING) {
            slots_usage += p->num_slots;
            p->user->busy += p->num_slots;
            p->user->jobs++;
        } else {
            p->user->queue++;
        }
    }

    if (slots_usage != busy_slots) {
        printf("Error: invalid slots: %d vs %d\n", slots_usage, busy_slots);
        busy_slots = slots_usage;
    }
    if (timeouts > 0)
        next_run_job();
    return slots_usage;
}

/* Check if target_pid is a descendant (child, grandchild, etc.) of parent_pid.
   Reads /proc/<pid>/children recursively. Returns 1 if yes, 0 if no. */
static int is_descendant_pid(pid_t parent_pid, pid_t target_pid) {
    char path[256];
    char buf[4096];
    int fd;
    ssize_t n;

    snprintf(path, sizeof(path), "/proc/%d/task/%d/children", parent_pid, parent_pid);
    fd = open(path, O_RDONLY);
    if (fd == -1) {
        return 0;
    }

    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';

    char *saveptr;
    char *token = strtok_r(buf, " ", &saveptr);
    while (token != NULL) {
        pid_t child_pid = (pid_t)atoi(token);
        if (child_pid == target_pid) {
            return 1;
        }
        if (is_descendant_pid(child_pid, target_pid)) {
            return 1;
        }
        token = strtok_r(NULL, " ", &saveptr);
    }

    return 0;
}

/* Count direct child PIDs of a process by reading /proc/<pid>/children.
   Returns the number of children, 0 if none or error. */
static int count_child_pids(pid_t parent_pid) {
    char path[256];
    char buf[4096];
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/task/%d/children", parent_pid, parent_pid);
    fd = open(path, O_RDONLY);
    if (fd == -1) {
        return 0;
    }

    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';

    int count = 0;
    char *saveptr;
    char *token = strtok_r(buf, " ", &saveptr);
    while (token != NULL) {
        count++;
        token = strtok_r(NULL, " ", &saveptr);
    }
    return count;
}

/* Find which running job a PID belongs to.
   If deep_search != 0, also checks child/grandchild processes.
   Returns jobid if found, -1 if not. */
int s_find_pid(pid_t target_pid, int deep_search) {
    if (target_pid <= 0) {
        return -1;
    }

    size_t n = vec_size(&active_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state != RUNNING && p->state != PAUSE) {
            continue;
        }
        if (p->pid <= 0) {
            continue;
        }

        if (p->pid == target_pid) {
            return p->jobid;
        }

        if (deep_search && is_descendant_pid(p->pid, target_pid)) {
            return p->jobid;
        }
    }

    return -1;
}

// return 1 for running, other is dead
int s_check_running_pid(pid_t pid) {
    if (pid <= 0) {
        return 0;
    }

    // kill(pid, 0) 不真正发送信号
    if (kill(pid, 0) == 0) {
        return 1;
    }

    // EPERM 说明进程存在但无权限
    if (errno == EPERM) {
        return 1;
    }
    return 0;
}


/* s_check_relink removed — auto-reconnect branch handles this via RECONNECT protocol */

static struct Job *findjob_holding_client() {
    size_t n = vec_size(&active_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state == HOLDING_CLIENT) return p;
    }
    return 0;
}

struct Job *find_finished_job(int jobid) {
    int idx = find_finished_idx(jobid);
    return (idx >= 0) ? (struct Job *)vec_get(&finished_jobs, (size_t)idx) : NULL;
}

static int count_not_finished_jobs() {
    return (int)vec_size(&active_jobs);
}

static void add_notify_errorlevel_to(struct Job *job, int jobid) {
    int *p;
    int newsize = (job->notify_errorlevel_to_size + 1) * sizeof(int);
    p = (int *)realloc(job->notify_errorlevel_to, newsize);

    if (p == 0) {
        error(
            "Cannot allocate more memory for notify_errorlist_to for jobid %i,"
            " having already %i elements",
            job->jobid, job->notify_errorlevel_to_size);
    }

    job->notify_errorlevel_to = p;
    job->notify_errorlevel_to_size += 1;
    job->notify_errorlevel_to[job->notify_errorlevel_to_size - 1] = jobid;
}

void s_kill_all_jobs(int s, struct User *user,
                     const struct WorkTreeAuth *auth) {
    /* The announced count and the PID list must agree, so both are built from
     * the same work-tree permission test (a bulk kill must not reach into a
     * tree that an individual `-k` would refuse). */
    int count = 0;
    size_t i;
    size_t n = vec_size(&active_jobs);
    char err[256];
    struct Msg m = default_msg();

    for (i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state == RUNNING && (user == USER(0) || p->user == user)
            && work_tree_job_allowed(p, user, auth, err, sizeof(err)))
            count++;
    }

    m.type = COUNT_RUNNING;
    m.u.count_running = count;
    send_msg(s, &m);

    /* send running job PIDs */
    for (i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state == RUNNING && (user == USER(0) || p->user == user)
            && work_tree_job_allowed(p, user, auth, err, sizeof(err))) {
            send(s, &p->pid, sizeof(int), 0);
        }
    }
}

void s_count_running_jobs(int s, struct User *user,
                          const struct WorkTreeAuth *auth) {
    int count = 0;
    size_t n = vec_size(&active_jobs);
    struct Msg m = default_msg();
    /* -R is a read-only count: it follows list visibility (all jobs by
     * default, filtered only by an explicit --work-tree), not the permission
     * rules used by operations. */
    const char *filter = work_tree_list_filter(auth);

    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state == RUNNING && (user == USER(0) || p->user == user)
            && work_tree_list_visible(p, filter))
            ++count;
    }

    m.type = COUNT_RUNNING;
    m.u.count_running = count;
    send_msg(s, &m);
}

void s_add_wtime(int s, int jobid, int64_t add_wtime) {
    if (jobid == 0) {
        snprintf(buff, 255, "Error: job ID is not specified. Use --job [jobid] or -J [jobid].\n");
        send_list_line(s, buff);
        return;
    }

    struct Job *p = findjob(jobid);
    if (p == NULL) {
        snprintf(buff, 255, "cannot find Job by id: %d\n", jobid);
        send_list_line(s, buff);
        return;
    }

    int64_t abs_wtime = i64abs(p->wall_time);

    /* Check for INT64 overflow */
    if (add_wtime > 0 && abs_wtime > INT64_MAX - add_wtime) {
        time_repr_t r = format_time(abs_wtime);
        snprintf(buff, 255,
                 "Error: [%d], wall-time overflow after adding %.3f%c\n",
                 jobid, r.value, r.unit);
        send_list_line(s, buff);
        return;
    }

    int64_t new_wtime = abs_wtime + add_wtime;
    if (new_wtime <= 0) {
        time_repr_t old_r = format_time(i64abs(p->wall_time));
        time_repr_t new_r = format_time(i64abs(new_wtime));
        snprintf(buff, 255,
                 "Error: [%d], negative wall-time after change %.3f%c => %.3f%c\n",
                 jobid, old_r.value, old_r.unit, new_r.value, new_r.unit);
        send_list_line(s, buff);
        return;
    }
    p->wall_time = (p->wall_time < 0) ? -new_wtime : new_wtime;

    insert_or_replace_DB(p, "Jobs");
    time_repr_t r = format_time(i64abs(p->wall_time));
    snprintf(buff, 255, "Set [%d] wall-time as %.3f %c\n", jobid,
             r.value, r.unit);
    send_list_line(s, buff);
    printf("s_add_wtime(): %s", buff);
}

static char *get_ofile_from_FD(int pid) {
    char path[256], buff[256] = "";
    snprintf(path, 255, "/proc/%d/fd/1", pid);
    ssize_t len = readlink(path, buff, sizeof(buff) - 1);
    if (len == -1 || len == 0) {
        return NULL;
    }
    buff[len] = '\0';
    int namesize = (int)len + 1;
    char *f = (char *)malloc(namesize);
    strncpy(f, buff, namesize);
    return f;
}

void s_mark_job_running(int jobid) {
    struct Job *p = findjob(jobid);
    if (!p) {
        error("Cannot mark the jobid %i RUNNING.", jobid);
    }
    /* RELINK removed in auto-reconnect branch */
    if (p->output_filename == NULL) {
        p->output_filename = get_ofile_from_FD(p->pid);
    }
    if (is_sleep(p) == 1) {
        p->state = PAUSE;
#ifdef LT_GPU
        s_gpu_sync(p);
#endif
        check_notify_list(p->jobid);
        return;
    }
    if (config_running(p)) {
        error("Err. in s_mark_job_running(): Cannot mark Job %d as RUNNING "
              "from state %i\n",
              jobid, p->state);
    }
}

/* -1 means nothing awaken, otherwise returns the jobid awaken */
int wake_hold_client() {
    struct Job *p;
    p = findjob_holding_client();
    if (p) {
        p->state = QUEUED;
        check_notify_list(p->jobid);
        return p->jobid;
    }
    return -1;
}

/* A finished job is "failed" when it exited non-zero, died by a signal, or
 * carries a signal number. The enum keeps saying FINISHED; this is purely a
 * presentation decision. */
int job_result_failed(const struct Job *p) {
    if (p == NULL || p->state != FINISHED)
        return 0;
    return p->result.errorlevel != 0 || p->result.signal != 0
        || p->result.died_by_signal != 0;
}

const char *jstate2string_user(const struct Job *p) {
    return jstate2string_user_ex(p->state, job_result_failed(p));
}

/* Single place that decides how a job's command is rendered: never NULL, and
 * command_strip (the env/shell prefix local-tasker prepends) is skipped when it
 * still points inside the string. Used by list.c, job_ops.c and -i output. */
const char *job_command_shown(const struct Job *p) {
    const char *cmd;
    size_t len;

    if (p == NULL || p->command == NULL)
        return "";
    cmd = p->command;
    len = strlen(cmd);
    if (p->command_strip > 0 && (size_t)p->command_strip <= len)
        cmd += p->command_strip;
    return cmd;
}

/*
void s_list_plain(int s) {
  struct Job *p;
  char *buffer;

  / Show Queued or Running jobs /
  p = firstjob.next;
  while (p != 0) {
    if (p->state != HOLDING_CLIENT) {
      buffer = joblist_line_plain(p);
      send_list_line(s, buffer);
      free(buffer);
    }
    p = p->next;
  }

  p = first_finished_job.next;

  / Show Finished jobs /
  while (p != 0) {
    buffer = joblist_line_plain(p);
    send_list_line(s, buffer);
    free(buffer);
    p = p->next;
  }
}
*/

static struct Job *newjobptr() {
    struct Job *p = (struct Job *)calloc(sizeof(struct Job), sizeof(char));
    if (p) vec_push(&active_jobs, p);
    return p;
}

/* Returns -1 if no last job id found */
static int find_last_jobid_in_queue(int neglect_jobid) {
    int last_jobid = -1;
    size_t n = vec_size(&active_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->jobid != neglect_jobid && p->jobid > last_jobid)
            last_jobid = p->jobid;
    }
    return last_jobid;
}

/* Returns -1 if no last job id found */
static int find_last_stored_jobid_finished() {
    int last_jobid = -1;
    size_t n = vec_size(&finished_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
        if (p->jobid > last_jobid) last_jobid = p->jobid;
    }
    return last_jobid;
}

/* Drop a half-created job after the client disappeared while sending its
 * payload. It is still in active_jobs (newjobptr() pushes it), but must be
 * removed without ever being dispatched. */
static void discard_incomplete_newjob(struct Job *p) {
    if (p == NULL) return;
    int idx = findjob_idx(p->jobid);
    if (idx >= 0) {
        delete_DB(p->jobid, "Jobs");
        vec_remove(&active_jobs, (size_t)idx);
    }
    destroy_job(p);
}

/* Returns job id or -1 on error */
int s_newjob(int s, struct Msg *m, struct User *user) {
    s_update_slots_usage();

    struct Job *p = NULL;
    int res;

    /* Never trust the client: the tag arrives in a fixed-size field and must
     * be NUL-terminated, non-empty if present and free of control characters.
     * An invalid tag rejects the submission instead of creating a half job. */
    if (strnlen(m->auth.work_tree, sizeof(m->auth.work_tree))
            == sizeof(m->auth.work_tree)
        || !work_tree_tag_valid(m->auth.work_tree)) {
        snprintf(buff, sizeof(buff), "Error: invalid --work-tree tag\n");
        send_list_line(s, buff);
        return -1;
    }
    // int waitjob_flag = 0; // 0 for newjob, 1 for WAIT and 2 for DELINK
    if (m->jobid != 0) {
        p = findjob(m->jobid);
        // if p == NULL => Manual Relink
        if (p != NULL) {
            // WAIT for restore queued tasks
            if (p->state == DELINK) {
                ; // waitjob_flag = 2;
            } else if (p->state == WAIT) {
                // jobDB_wait_num--;
                ; // waitjob_flag = 1;
            } else if (p->state == LOCKED) {
                // jobDB_wait_num--;
                ; // waitjob_flag = 1;
            } else {
                snprintf(buff, sizeof(buff),
                         "Error: jobid %d already exists and is not available\n",
                         m->jobid);
                send_list_line(s, buff);
                return -1;
            }

            /* A relink (-J <id>) must not be usable to take over another
             * user's job, nor a job protected by a work-tree tag. The owner
             * has to pass the matching --work-tree again. */
            if (p->user != NULL && p->user != user) {
                snprintf(buff, sizeof(buff),
                         "Error: jobid %d belongs to another user\n", m->jobid);
                send_list_line(s, buff);
                return -1;
            }
            if (work_tree_tag_is_set(p->work_tree)
                && !(work_tree_tag_is_set(m->auth.work_tree)
                     && strcmp(p->work_tree, m->auth.work_tree) == 0)) {
                snprintf(buff, sizeof(buff),
                         "Error: jobid %d is work-tree protected\n", m->jobid);
                send_list_line(s, buff);
                return -1;
            }
        }
    }

    /* A finished job ID must not be silently re-created as a new active job:
     * that would make one ID refer to two different jobs (and the finished
     * record, possibly work-tree protected, could be shadowed in listings). */
    if (p == NULL && m->jobid != 0 && find_finished_job(m->jobid) != NULL) {
        snprintf(buff, sizeof(buff),
                 "Error: jobid %d already exists and is not available\n",
                 m->jobid);
        send_list_line(s, buff);
        return -1;
    }

    if (p == NULL) {
        p = newjobptr();
        if (m->jobid != 0) {
            p->jobid = m->jobid;
            jobids = jobids > m->jobid ? jobids : m->jobid + 1;
        } else {
            p->jobid = jobids++;
        }
        if (count_not_finished_jobs() < max_jobs) {
            p->state = QUEUED;
        } else {
            p->state = HOLDING_CLIENT;
        }

        /* RELINK removed in auto-reconnect branch */
    }
    // save the user and record the number of waiting jobs
    p->user = user;
    p->client_socket = s;
    /* Assign the work-tree tag. On a reconnect/relink of an existing tagged
     * job the client sends no tag (it never learns it), so keep the stored one
     * instead of wiping it. */
    if (m->auth.work_tree[0] != '\0') {
        free(p->work_tree);
        p->work_tree = strdup(m->auth.work_tree);
        if (p->work_tree == NULL)
            error("Cannot allocate memory for the work-tree tag");
    }
    /* Normalise before any quota check, queue/busy accounting or DB insert:
       a slot-less job would satisfy every `busy + n > max` comparison and thus
       silently bypass the per-user limit. */
    {
        int requested = m->u.newjob.num_slots;
        p->num_slots = normalize_num_slots(requested);
        if (p->num_slots != requested) {
            warning("Job %i requested %i slots; using %i (minimum 1)",
                    p->jobid, requested, p->num_slots);
        }
    }
    p->no_cpu_binding = m->u.newjob.no_cpu_binding;

    /* Reject if job requests more slots than the user's max_slots limit.
       max_slots <= 0 means unlimited (e.g. root). */
    if (user->max_slots > 0 && p->num_slots > user->max_slots) {
        printf("Error: job %d requests %d slots but user '%s' max is %d\n",
               p->jobid, p->num_slots, user->name, user->max_slots);
        snprintf(buff, sizeof(buff),
                 "Error: job [%d] requests %d slots but user '%s' max is %d\n",
                 p->jobid, p->num_slots, user->name, user->max_slots);
        send_list_line(s, buff);
        /* Remove from active_jobs and clean up */
        for (size_t ii = 0; ii < vec_size(&active_jobs); ii++) {
            if (vec_get(&active_jobs, ii) == p) {
                vec_remove(&active_jobs, ii);
                break;
            }
        }
        destroy_job(p);
        return -1;
    }
    p->store_output = m->u.newjob.store_output;
    p->should_keep_finished = m->u.newjob.should_keep_finished;
    p->notify_errorlevel_to = 0;
    p->notify_errorlevel_to_size = 0;
    p->depend_on_size = m->u.newjob.depend_on_size;
    p->depend_on = 0;

    if (p->state != DELINK) {
        /* Effective wall-time cap: min(the user's request, this user's limit,
         * the global limit). The per-user limit comes from config [user:NAME]
         * and was already clamped to the global value at load time. */
        p->wall_time = get_max_wall_time();
        if (p->user != NULL && p->user->max_wall_time > 0 &&
            p->user->max_wall_time < p->wall_time) {
            p->wall_time = p->user->max_wall_time;
        }
        // printf("wall time = %d\n", m->u.newjob.wall_time);
        if (p->wall_time > m->u.newjob.wall_time) {
            p->wall_time = m->u.newjob.wall_time;
        }
    }
    /* this error level here is used internally to decide whether a job should
     * be run or not so it only matters whether the error level is 0 or not.
     * thus, summing the absolute error levels of all dependencies is
     * sufficient.*/
    if (p->state != WAIT && p->state != DELINK)
        p->schedule_time = m->u.newjob.schedule_time;
    p->dependency_errorlevel = 0;
    if (m->u.newjob.depend_on_size) {
        int *depend_on;
        int foo = 0;
        depend_on = recv_ints(s, &foo);
        if (depend_on == NULL || foo != p->depend_on_size) {
            warning("s_newjob: truncated dependency list for jobid %i (%i/%i)",
                    p->jobid, foo, p->depend_on_size);
            free(depend_on);
            discard_incomplete_newjob(p);
            return -1;
        }

        /* Depend on the last queued job. */
        int idx = 0;
        for (int i = 0; i < p->depend_on_size; i++) {
            /* filter out dependencies that are current jobs */
            if (depend_on[i] >= p->jobid) {
                continue;
            }

            p->depend_on =
                (int *)realloc(p->depend_on, (idx + 1) * sizeof(int));
            /* As we already have 'p' in the queue,
             * neglect it during the find_last_jobid_in_queue() */
            if (depend_on[i] == -1) {
                p->depend_on[idx] = find_last_jobid_in_queue(p->jobid);

                /* We don't trust the last jobid in the queue (running or
                 * queued) if it's not the last added job. In that case, let the
                 * next control flow handle it as if it could not do_depend on
                 * any still queued job. */
                if (last_finished_jobid > p->depend_on[idx]) {
                    p->depend_on[idx] = -1;
                }

                /* If it's queued still without result, let it know
                 * its result to p when it finishes. */
                if (p->depend_on[idx] != -1) {
                    struct Job *depended_job;
                    depended_job = findjob(p->depend_on[idx]);
                    if (depended_job != 0) {
                        add_notify_errorlevel_to(depended_job, p->jobid);
                    } else {
                        warning("The jobid %i is queued to do_depend on the "
                                "jobid %i"
                                " suddenly non existent in the queue",
                                p->jobid, p->depend_on[idx]);
                    }
                } else /* Otherwise take the finished job, or the
                          last_errorlevel */
                {
                    if (depend_on[i] == -1) {
                        int ljobid = find_last_stored_jobid_finished();
                        p->depend_on[idx] = ljobid;

                        /* If we have a newer result stored, use it */
                        /* NOTE:
                         *   Reading this now, I don't know how ljobid can be
                         *   greater than last_finished_jobid */
                        if (last_finished_jobid < ljobid) {
                            struct Job *parent;
                            parent = find_finished_job(ljobid);
                            if (!parent) {
                                error("jobid %i suddenly disappeared from the "
                                      "finished list",
                                      ljobid);
                            }
                            p->dependency_errorlevel +=
                                abs(parent->result.errorlevel);
                        } else {
                            p->dependency_errorlevel += abs(last_errorlevel);
                        }
                    }
                }
            } else {
                /* The user decided what's the job this new job depends on */
                struct Job *depended_job;
                p->depend_on[idx] = depend_on[i];
                depended_job = findjob(p->depend_on[idx]);

                if (depended_job != 0) {
                    add_notify_errorlevel_to(depended_job, p->jobid);
                } else {
                    struct Job *parent;
                    parent = find_finished_job(p->depend_on[idx]);
                    if (parent) {
                        p->dependency_errorlevel +=
                            abs(parent->result.errorlevel);
                    } else {
                        /* We consider as if the job not found
                           didn't finish well */
                        p->dependency_errorlevel += 1;
                    }
                }
            }
            idx++;
        }
        free(depend_on);
        p->depend_on_size = idx;
    }

    /* if dependency list is empty after removing invalid dependencies, make it
     * independent */
    if (p->depend_on_size == 0) {
        p->depend_on = 0;
    }

    if (p->state != DELINK && p->state != WAIT && p->state != LOCKED) {
        pinfo_init(&p->info);
        pinfo_set_enqueue_time(&p->info);
    }

    /* load the command.
     * command_size counts the payload; the +1 and the explicit terminator make
     * the server independent of whether the client included the NUL (a shorter
     * or foreign client would otherwise make every later strcmp()/strlen() run
     * past the allocation). A negative size is treated as "no command" instead
     * of being handed to recv_bytes()/malloc(). */
    int command_size = m->u.newjob.command_size;
    if (command_size < 0)
        command_size = 0;
    char *cmd = malloc(command_size > 0 ? (size_t)command_size + 1 : 1);
    if (cmd == 0) {
        error("Cannot allocate memory in s_newjob command_size (%i)",
              command_size);
    }
    res = recv_bytes(s, cmd, command_size);
    if (res != command_size) {
        /* The client vanished mid-request; never kill the server for that. */
        warning("s_newjob: short read of command for jobid %i (%i/%i)",
                p->jobid, res, command_size);
        free(cmd);
        discard_incomplete_newjob(p);
        return -1;
    }
    cmd[command_size] = '\0';

    p->command = cmd;
    p->command_strip = m->u.newjob.command_size_strip;

    /* load the work dir */
    p->work_dir = 0;
    if (m->u.newjob.path_size > 0) {
        char *ptr;
        ptr = (char *)malloc((size_t)m->u.newjob.path_size + 1);
        if (ptr == 0) {
            error("Cannot allocate memory in s_newjob path_size(%i)",
                  m->u.newjob.path_size);
        }
        res = recv_bytes(s, ptr, m->u.newjob.path_size);
        if (res != m->u.newjob.path_size) {
            warning("s_newjob: short read of work dir for jobid %i (%i/%i)",
                    p->jobid, res, m->u.newjob.path_size);
            free(ptr);
            discard_incomplete_newjob(p);
            return -1;
        }
        ptr[m->u.newjob.path_size] = '\0';
        p->work_dir = ptr;
    }

    /* load the label */
    p->label = NULL;
    if (m->u.newjob.label_size > 0) {
        char *ptr;
        ptr = (char *)malloc((size_t)m->u.newjob.label_size + 1);
        if (ptr == 0) {
            error("Cannot allocate memory in s_newjob label_size(%i)",
                  m->u.newjob.label_size);
        }
        res = recv_bytes(s, ptr, m->u.newjob.label_size);
        if (res != m->u.newjob.label_size) {
            warning("s_newjob: short read of label for jobid %i (%i/%i)",
                    p->jobid, res, m->u.newjob.label_size);
            free(ptr);
            discard_incomplete_newjob(p);
            return -1;
        }
        ptr[m->u.newjob.label_size] = '\0';
        p->label = ptr;
    }


    /* load the info */
    if (m->u.newjob.env_size > 0) {
        char *ptr;
        ptr = (char *)malloc((size_t)m->u.newjob.env_size + 1);
        if (ptr == 0) {
            error("Cannot allocate memory in s_newjob env_size(%i)",
                  m->u.newjob.env_size);
        }
        res = recv_bytes(s, ptr, m->u.newjob.env_size);
        if (res != m->u.newjob.env_size) {
            warning("s_newjob: short read of environment for jobid %i (%i/%i)",
                    p->jobid, res, m->u.newjob.env_size);
            free(ptr);
            discard_incomplete_newjob(p);
            return -1;
        }
        ptr[m->u.newjob.env_size] = '\0';
        pinfo_addinfo(&p->info, m->u.newjob.env_size + 100, "Environment:\n%s",
                      ptr);
        free(ptr);
    }

#ifdef LT_GPU
    /* Optional trailing GPU request (-g), after the environment payload. The
     * size is validated before reading anything; a short read discards the
     * half-created job exactly like the other payload reads above. */
    {
        int gpu_spec_size = m->u.newjob.gpu_spec_size;
        if (gpu_spec_size < 0 || gpu_spec_size > 1024) {
            warning("s_newjob: invalid GPU spec size %i for jobid %i",
                    gpu_spec_size, p->jobid);
            send_list_line(s, "Error: invalid GPU request size\n");
            discard_incomplete_newjob(p);
            return -1;
        }
        if (gpu_spec_size > 0) {
            char *spec = (char *)malloc((size_t)gpu_spec_size + 1);
            if (spec == NULL)
                error("Cannot allocate memory in s_newjob gpu_spec_size(%i)",
                      gpu_spec_size);
            res = recv_bytes(s, spec, gpu_spec_size);
            if (res != gpu_spec_size) {
                warning("s_newjob: short read of GPU spec for jobid %i (%i/%i)",
                        p->jobid, res, gpu_spec_size);
                free(spec);
                discard_incomplete_newjob(p);
                return -1;
            }
            spec[gpu_spec_size] = '\0';
            if (p->gpu == NULL) {
                struct GpuJob *g =
                    (struct GpuJob *)calloc(1, sizeof(struct GpuJob));
                char gpu_err[256] = "";
                if (g == NULL)
                    error("Cannot allocate GPU job state for jobid %i",
                          p->jobid);
                if (!gpu_parse_spec(spec, g, gpu_err, sizeof(gpu_err))) {
                    send_gpu_error(s, gpu_err[0] ? gpu_err
                                                 : "invalid GPU request syntax");
                    free(g);
                    free(spec);
                    discard_incomplete_newjob(p);
                    return -1;
                }
                if (!gpu_is_available()) {
                    send_gpu_error(s, "GPU is not available on this server");
                    free(g);
                    free(spec);
                    discard_incomplete_newjob(p);
                    return -1;
                }
                if (!gpu_validate_request(g, user, gpu_err, sizeof(gpu_err))) {
                    send_gpu_error(s, gpu_err);
                    free(g);
                    free(spec);
                    discard_incomplete_newjob(p);
                    return -1;
                }
                snprintf(g->spec, sizeof(g->spec), "%s", spec);
                g->is_gpu = 1;
                p->gpu = g;
            }
            free(spec);
        }
    }
#endif

    if (p->state == WAIT) {
        p->state = QUEUED;
        p->user->queue++;
#ifdef LT_GPU
        s_gpu_sync(p);
#endif
    } else if (p->state == QUEUED) {
#ifdef LT_GPU
        /* Write the GPU row first: if the server crashes between the two
         * writes, an orphan GpuJobs row is dropped on the next startup rather
         * than a GPU job appearing in Jobs without its GPU request. */
        if (p->gpu != NULL)
            s_gpu_sync(p);
#endif
        int dbres = insert_DB(p, "Jobs");
        if (dbres != 0)
            warning("Cannot persist job %i to DB (Jobs)", p->jobid);
        p->user->queue++;
    } else if (p->state == LOCKED) {
#ifdef LT_GPU
        s_gpu_sync(p);
#endif
    } else {
#ifdef LT_GPU
        if (p->gpu != NULL)
            s_gpu_sync(p);
#endif
        int dbres = insert_DB(p, "Jobs");
        if (dbres != 0)
            warning("Cannot persist job %i to DB (Jobs)", p->jobid);
        p->user->queue++;
    }

    set_jobids_DB(jobids);
    return p->jobid;
}

/* This assumes the jobid exists */
void s_delete_job(int jobid) {
    int idx = findjob_idx(jobid);
    if (idx < 0)
        error("Job to be removed not found. jobid=%i", jobid);

    struct Job *p = (struct Job *)vec_remove(&active_jobs, (size_t)idx);
    delete_DB(jobid, "Jobs");
#ifdef LT_GPU
    /* Safety net: a queued job should not be accounted, but if an abnormal
     * path left an allocation charged, release it before destroy_job() (which
     * also deletes the GPU DB row via gpu_job_free()). */
    if (p != NULL && p->gpu != NULL && p->gpu->accounted)
        gpu_job_release(p);
#endif
    destroy_job(p);
    /* Release any --wait-time/-w waiters with "job no longer exists". */
    check_notify_list(jobid);
}

/* -1 if no one should be run. */
/*
    next_run_job()
    in `server.c`
    s_mark_job_running(newjob);
    s_runjob(newjob, conn);
*/
static void wake_all_held_clients(void) {
    int awaken_job;
    while ((awaken_job = wake_hold_client()) != -1) {
        struct Job *p = findjob(awaken_job);
        if (p) s_send_newjob_ok(p->client_socket, awaken_job);
    }
}

#ifdef LT_GPU
/* GPU priority pass: walk active_jobs in queue order and dispatch every
 * QUEUED GPU job whose GPU request can be satisfied now and whose CPU slot /
 * dependency / schedule / client conditions match the normal QUEUED branch.
 * GPU allocation happens here, before s_mark_job_running()/config_running();
 * the latter only flips state and accounts CPU slots. Returns the number of
 * dispatched jobs. */
static int s_dispatch_gpu_jobs(void) {
    int dispatched = 0;
    size_t n = vec_size(&active_jobs);

    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p == NULL || !s_job_is_gpu(p))
            continue;
        if (p->state != QUEUED)
            continue;
        if (p->user == NULL)
            continue;

        if (p->depend_on_size) {
            int ready = 1;
            for (int k = 0; k < p->depend_on_size; k++) {
                if (!job_dependency_satisfied(p->depend_on[k])) {
                    ready = 0;
                    break;
                }
            }
            if (!ready) continue;
        }

        if (p->schedule_time > 0 && get_monotonic_sec() < p->schedule_time)
            continue;
        if (p->client_socket <= 0) continue;

        {
            int free_slots = max_slots - busy_slots;
            if (free_slots < p->num_slots) continue;
        }
        if (p->user->max_slots > 0 &&
            p->user->max_slots - p->user->busy < p->num_slots)
            continue;

        {
            char err[256] = "";
            int rc = gpu_job_allocate(p, err, sizeof(err));
            if (rc == 0)
                continue; /* GPUs busy: a later, smaller GPU job may fit */
            if (rc < 0) {
                warning("Job %i: GPU allocation failed: %s", p->jobid,
                        err[0] ? err : "internal error");
                continue;
            }
        }

        if (p->user->queue > 0)
            p->user->queue--;
        s_mark_job_running(p->jobid);
        gpu_db_upsert(p);
        s_send_runjob(p->client_socket, p->jobid);
        dispatched++;
    }
    return dispatched;
}
#endif

int next_run_job(void) {
    static int last_uid = 0;
    int dispatched = 0;
#ifdef LT_GPU
    dispatched += s_dispatch_gpu_jobs();
#endif

    while (1) {
        size_t n = vec_size(&active_jobs);
        if (n == 0) break;

        /* ---- Round-robin: one job per user per round (QUEUED or PAUSE-timeout) ---- */
        int found = 0;
        for (int i = 0; i < vec_size(&users_vec); i++) {
            int uid = (last_uid + i) % vec_size(&users_vec);
            if (USER(uid)->queue == 0) continue;

            int free_slots = max_slots - busy_slots;
            if (free_slots <= 0) break;

            for (size_t j = 0; j < n; j++) {
                struct Job *p = (struct Job *)vec_get(&active_jobs, j);
                if (p->user != USER(uid)) continue;
#ifdef LT_GPU
                /* GPU jobs only run through the GPU priority pass above;
                 * never through the CPU branch (including PAUSE<0 requeue). */
                if (s_job_is_gpu(p)) continue;
#endif

                if (p->state == QUEUED) {
                    if (p->depend_on_size) {
                        int ready = 1;
                        for (int k = 0; k < p->depend_on_size; k++) {
                            if (!job_dependency_satisfied(p->depend_on[k])) {
                                ready = 0;
                                break;
                            }
                        }
                        if (!ready) continue;
                    }

                    if (p->schedule_time > 0 && get_monotonic_sec() < p->schedule_time) continue;
                    if (p->client_socket <= 0) continue;  /* no client connected */

                    if (free_slots < p->num_slots) continue;
                    /* max_slots <= 0 means "unlimited" (root); a plain
                     * subtraction would then reject every job. */
                    if (USER(uid)->max_slots > 0 &&
                        USER(uid)->max_slots - USER(uid)->busy < p->num_slots) continue;

                    USER(uid)->queue--;
                    s_mark_job_running(p->jobid);
                    s_send_runjob(p->client_socket, p->jobid);
                    last_uid = (uid + 1) % vec_size(&users_vec);
                    found = 1;
                    dispatched++;
                    break;
                }

                if (p->state == PAUSE && p->wall_time < 0) {
                    /* A requeued job keeps its dependencies; it must not
                     * resume ahead of them just because its cooldown ended. */
                    if (p->depend_on_size) {
                        int ready = 1;
                        for (int k = 0; k < p->depend_on_size; k++) {
                            if (!job_dependency_satisfied(p->depend_on[k])) {
                                ready = 0;
                                break;
                            }
                        }
                        if (!ready) continue;
                    }
                    /* Cooldown gate: the process must have burned through
                     * |wall_time| (= old limit + 24h) of CPU time before the
                     * automatic retry. The condition used to be inverted, so a
                     * timed-out job was re-dispatched on the very next scan
                     * (adding 24h to the displayed limit while it kept
                     * running), which made --wtime look like a no-op. */
                    if (get_cpu_time_by_pid(p->pid) < i64abs(p->wall_time)) continue;
                    if (free_slots < p->num_slots) continue;
                    if (USER(uid)->max_slots > 0 &&
                        USER(uid)->max_slots - USER(uid)->busy < p->num_slots) continue;

                    /* PAUSE -> RUNNING: mirror the QUEUED branch's queue--,
                     * so the requeued job stops counting as queued. */
                    if (USER(uid)->queue > 0) USER(uid)->queue--;
                    config_running(p);
                    s_send_runjob(p->client_socket, p->jobid);
                    last_uid = (uid + 1) % vec_size(&users_vec);
                    found = 1;
                    dispatched++;
                    break;
                }
            }
        }

        if (!found) break;
        wake_all_held_clients();
    }

    return dispatched;
}

/* How many finished jobs to retain, from config [global] LT_MAXFINISHED. */
static int get_max_finished_jobs() {
    return config_global()->max_finished;
}


/* Add the job to the finished queue. */
static void new_finished_job(struct Job *j) {
    int max = get_max_finished_jobs();

    /* If too many jobs, wipe out the first (oldest) */
    if ((int)vec_size(&finished_jobs) >= max) {
        struct Job *old = (struct Job *)vec_remove(&finished_jobs, 0);
        destroy_job(old);
    }
    vec_push(&finished_jobs, j);

    int err = insert_DB(j, "Finished");
    if (err == 0) {
        delete_DB(j->jobid, "Jobs");
    } else {
        warning("Cannot persist job %i to DB (Finished)", j->jobid);
    }
    /* 无论 DB 插入是否成功，都清理 cgroup 和 CPU 绑定，避免资源泄漏 */
    cgroups_clean_job(j);
#ifdef LT_CPU_BIND
    if (j->cpu_alloc) {
        cpu_bind_free((struct CpuAlloc *)j->cpu_alloc);
        j->cpu_alloc = NULL;
    }
    if (cpu_bind_defrag_enabled())
        cpu_bind_defrag_start();
#endif
}

static int job_is_in_state(int jobid, enum Jobstate state) {
    struct Job *p;

    p = findjob(jobid);
    if (p == 0) {
        return 0;
    }
    if (p->state == state) {
        return 1;
    }
    return 0;
}

int job_is_running(int jobid) {
    return job_is_in_state(jobid, RUNNING);
}

int job_is_holding_client(int jobid) {
    return job_is_in_state(jobid, HOLDING_CLIENT);
}

/* job_finished from running to jobid */
void job_finished(const struct Result *result, int jobid) {
    /* Idempotent: a duplicate/late ENDJOB (or the disconnect cleanup racing
     * with ENDJOB) must never abort the server. The guard has to be before
     * free_cores(), otherwise the slots would be released twice. */
    int idx = findjob_idx(jobid);
    if (idx < 0) {
        warning("job_finished: jobid %i already finished or removed", jobid);
        return;
    }

    if (busy_slots < 0) {
        error("Wrong state in the server. busy_slots = %i instead of greater "
              "than 0",
              busy_slots);
    }

    struct Job *p = (struct Job *)vec_get(&active_jobs, (size_t)idx);

    if (p->num_allocated != 0) free_cores(p);

    p->state = result->skipped ? SKIPPED : FINISHED;
    p->result = *result;
#ifdef LT_GPU
    /* Release charged device/user memory but keep the allocation/usage record
     * for the finished job; persist the final state and max usage. */
    if (p->gpu != NULL) {
        gpu_job_release(p);
        gpu_db_upsert(p);
    }
#endif
    last_finished_jobid = p->jobid;
    notify_errorlevel(p);

    pinfo_set_end_time(&p->info);
    if (result->real_sec == 0)
        p->info.start_time = p->info.enqueue_time = p->info.end_time;

    if (p->result.died_by_signal) {
        pinfo_addinfo(&p->info, 100, "Exit status: killed by signal %i\n",
                      p->result.signal);
    } else {
        pinfo_addinfo(&p->info, 100, "Exit status: died with exit code %i\n",
                      p->result.errorlevel);
    }

    /* Read the final cgroup counters while the job cgroup still exists.
     * new_finished_job() removes it below. */
    resource_finalize_job(p);

    /* Remove from active, optionally add to finished */
    vec_remove(&active_jobs, (size_t)idx);

    new_finished_job(p);
    check_notify_list(jobid);
}


#ifdef LT_GPU
/* Restart recovery for a restored RUNNING/PAUSE job: re-charge device/user
 * accounting for its persisted GPU assignment. A failure (e.g. configured
 * device is gone) is logged but does not discard the job; with accounted==0
 * no accounting is leaked. */
static void s_gpu_restore_restarted_job(struct Job *j) {
    if (j == NULL || j->gpu == NULL)
        return;
    j->gpu->is_gpu = 1;
    if (j->gpu->assigned_count <= 0)
        return;
    if (!gpu_job_restore(j))
        warning("Job %i: cannot restore GPU accounting on restart",
                j->jobid);
}
#endif

static void s_add_job(struct Job *j) {
    /* Jobs persisted by an older client may carry 0 slots; keep the in-memory
       accounting (busy_slots, free_cores(), dispatch checks) consistent with
       the minimum-one-slot rule enforced in s_newjob(). */
    j->num_slots = normalize_num_slots(j->num_slots);
#ifdef LT_GPU
    if (j->gpu != NULL)
        j->gpu->is_gpu = 1;
#endif
    if (j->state == RUNNING) {
        /* If pause_time > 0, the job was paused before restart — restore as PAUSE */
        if (j->info.pause_time > 0) {
            if (j->pid > 0 && s_check_running_pid(j->pid) == 1) {
                j->state = PAUSE;
                if (j->info.pause_time == 0)
                    j->info.pause_time = get_monotonic_sec();
                printf("pause job %d (frozen cgroup, waiting for continue)\n", j->jobid);
#ifdef LT_GPU
                s_gpu_restore_restarted_job(j);
#endif
                j->client_socket = 0;
                vec_push(&active_jobs, j);
                jobids = jobids > j->jobid ? jobids : j->jobid + 1;
                return;
            }
            /* PID dead — don't restore zombie, fall through to cleanup below */
        }
        if (j->pid > 0 && s_check_running_pid(j->pid) == 1) {
            /* Keep RUNNING — original client will reconnect via RECONNECT */
#ifdef LT_GPU
            s_gpu_restore_restarted_job(j);
#endif
            j->client_socket = 0;
            vec_push(&active_jobs, j);
            jobids = jobids > j->jobid ? jobids : j->jobid + 1;
            return;
        } else {
            delete_DB(j->jobid, "Jobs");
        }
    } else if (j->state == QUEUED || j->state == LOCKED) {
        /* Don't fork — original client will reconnect via RECONNECT protocol */
        printf("queue job %d (waiting for client reconnect)\n", j->jobid);
        j->client_socket = 0;
        if (j->user) j->user->queue++;
        vec_push(&active_jobs, j);
        jobids = jobids > j->jobid ? jobids : j->jobid + 1;
        return;
    } else if (j->state == PAUSE) {
        if (j->info.pause_time == 0)
            j->info.pause_time = get_monotonic_sec();
        printf("pause job %d (frozen cgroup, waiting for continue)\n", j->jobid);
#ifdef LT_GPU
        s_gpu_restore_restarted_job(j);
#endif
        j->client_socket = 0;
        vec_push(&active_jobs, j);
        jobids = jobids > j->jobid ? jobids : j->jobid + 1;
        return;
    }

    destroy_job(j);
}

void s_read_sqlite() {
    int num_jobs, *jobs_DB = NULL;
    struct Job *job;
    num_jobs = read_jobid_DB(&(jobs_DB), "Jobs");
    printf("Jobs: #%d\n", num_jobs);
    for (int i = 0; i < num_jobs; i++) {
        job = read_DB(jobs_DB[i], "Jobs");
        if (job == NULL) {
            printf("Error in reading DB %d\n", jobs_DB[i]);
        } else {
            s_add_job(job);
        }
    }

    // finished jobs
    num_jobs = read_jobid_DB(&(jobs_DB), "Finished");
    printf("Finished:\n");
    for (int i = 0; i < num_jobs; i++) {
        job = read_DB(jobs_DB[i], "Finished");
        if (job == NULL) {
            printf("Error in reading DB %d\n", jobs_DB[i]);
        } else {
            printf("add job: %d from %d\n", job->jobid, jobs_DB[i]);
            vec_push(&finished_jobs, job);
        }
    }
    free(jobs_DB);
}

void s_clear_finished_jobs(int s, struct User *user, int confirm,
                           int clear_tagged) {
    struct Msg m = default_msg();
    int is_root = (user != NULL && user->uid == 0);
    int total = 0;
    int tagged = 0;
    int cleared = 0;

    /* Root clears every finished job without asking. A normal user only ever
     * clears their own finished jobs; work-tree tagged jobs are counted for
     * the confirmation prompt and deleted only when clear_tagged was granted. */
    for (size_t i = 0; i < vec_size(&finished_jobs); i++) {
        struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
        if (!is_root && p->user != user)
            continue;
        total++;
        if (work_tree_job_has_tag(p))
            tagged++;
    }

    if (confirm) {
        /* Iterate backwards so removals don't shift unvisited indices. */
        for (size_t i = vec_size(&finished_jobs); i > 0; i--) {
            size_t idx = i - 1;
            struct Job *p = (struct Job *)vec_get(&finished_jobs, idx);
            if (!is_root && p->user != user)
                continue;
            if (work_tree_job_has_tag(p) && !is_root && !clear_tagged)
                continue;
            delete_DB(p->jobid, "Finished");
            vec_remove(&finished_jobs, idx);
            destroy_job(p);
            cleared++;
        }
    }

    m.type = ANSWER_CLEAR_FINISHED_JOBS;
    m.u.clear_finished_jobs.total = total;
    m.u.clear_finished_jobs.tagged = tagged;
    m.u.clear_finished_jobs.cleared = cleared;
    send_msg(s, &m);
}

void s_clear_finished(struct User *user, const struct WorkTreeAuth *auth) {
    size_t n = vec_size(&finished_jobs);
    char err[256];
    /* Iterate backwards so removals don't shift unvisited indices */
    for (size_t i = n; i > 0; i--) {
        size_t idx = i - 1;
        struct Job *p = (struct Job *)vec_get(&finished_jobs, idx);
        if ((p->user == user || user == USER(0))
            && work_tree_job_allowed(p, user, auth, err, sizeof(err))) {
            delete_DB(p->jobid, "Finished");
            vec_remove(&finished_jobs, idx);
            destroy_job(p);
        }
    }
}

void s_check_holdon() {
    size_t n = vec_size(&active_jobs);
    for (size_t i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->pid != 0 && p->state == PAUSE) {
            if (is_sleep(p) == 0) cgroups_freeze_job(p);
        }
    }
}

// run the jobs
void s_process_runjob_ok(int jobid, char *oname, int pid) {
    struct Job *p = findjob(jobid);
    if (p == NULL) {
        error("Job %i already run not found on runjob_ok", jobid);
    }
    if (p->state == PAUSE) {
        return;
    }
    if (p->state != RUNNING) {
        error("Job %i not running, but %i on runjob_ok", jobid, p->state);
    }

    p->pid = pid;
#ifdef LT_CPU_BIND
    /* allocate CPUs and create cpuset cgroup (before freezer) */
    if (cpu_bind_enabled() && !p->no_cpu_binding && p->num_allocated > 0) {
        p->cpu_alloc = cpu_bind_alloc_init(p->jobid, p->num_allocated);
        if (p->cpu_alloc) {
            cpu_bind_alloc((struct CpuAlloc *)p->cpu_alloc, p->num_allocated);
            struct CpuAlloc *ca = (struct CpuAlloc *)p->cpu_alloc;
            /* 只在分配成功时创建 cpuset cgroup */
            if (ca->error == 0 && ca->count > 0) {
                cgroups_set_cpuset(p->jobid, p->pid, p->cpu_alloc);
            } else {
                /* 分配失败：释放无用的 alloc，避免 cgroup 操作写空 cpuset.cpus */
                cpu_bind_free(ca);
                p->cpu_alloc = NULL;
            }
        }
    }
#endif
    /* 再创建 cpu + freezer cgroup（freezer 是最后创建的） */
    cgroups_create_job(p);
    if (oname != NULL && strlen(oname) != 0) {
        p->output_filename = oname;
    }
    pinfo_set_start_time_check(&p->info);
    if (pid > 0) {
        // printf("s_process_runjob_ok = %d\n", jobid);
        write_logfile(p);
        // if (p->state == PAUSE) {
        //  config_running(p);
        // }
        insert_or_replace_DB(p, "Jobs");
#ifdef LT_GPU
        s_gpu_sync(p);
#endif
    }
}

void s_send_runjob(int s, int jobid) {
    struct Msg m = default_msg();
    struct Job *p;
    char *env;
    int env_len = 0;

    p = findjob(jobid);
    if (p == 0) {
        error("Job %i was expected to run", jobid);
    }

    m.type = RUNJOB;

    /* TODO
     * We should make the dependencies update the jobids they're do_depending
     * on. Then, on finish, these could set the errorlevel to send to its
     * dependency childs. We cannot consider that the jobs will leave traces in
     * the finished job list
     * (-nf?) . */

    m.u.runjob.last_errorlevel = p->dependency_errorlevel;
    m.jobid = jobid;

    /* --setenv variables set on the server must reach the job environment.
     * The command runs in the client, so ship them with the RUNJOB and let
     * the client merge them into its own environment. */
    env = s_format_job_env(&env_len);
#ifdef LT_GPU
    /* Merge the GPU environment lines (CUDA_MPS_PINNED_DEVICE_MEM_LIMIT etc.)
     * into the same "NAME=VALUE\n"... NUL-terminated payload; env_size is the
     * total byte count including the trailing NUL. */
    {
        int gpu_env_len = 0;
        char *gpu_env = gpu_job_format_env(p, &gpu_env_len);
        if (gpu_env != NULL && gpu_env_len > 0) {
            int base_len = (env != NULL && env_len > 0) ? env_len - 1 : 0;
            int gpu_body = gpu_env_len - 1;
            int total = base_len + gpu_body + 1;
            char *merged = (char *)malloc((size_t)total);
            if (merged != NULL) {
                if (base_len > 0)
                    memcpy(merged, env, (size_t)base_len);
                memcpy(merged + base_len, gpu_env, (size_t)gpu_body);
                merged[total - 1] = '\0';
                free(env);
                env = merged;
                env_len = total;
            } else {
                warning("Cannot allocate the merged job environment buffer");
            }
            free(gpu_env);
        } else if (gpu_env != NULL) {
            free(gpu_env);
        }
    }
#endif
    m.u.runjob.env_size = env ? env_len : 0;

    send_msg(s, &m);
    if (env) {
        send_bytes(s, env, env_len);
        free(env);
    }
}

void s_send_last_id(int s) {
    struct Msg m = default_msg();

    m.type = LAST_ID;
    m.jobid = jobids - 1;
    send_msg(s, &m);
}

void notify_errorlevel(struct Job *p) {
    int i;

    last_errorlevel = p->result.errorlevel;

    for (i = 0; i < p->notify_errorlevel_to_size; ++i) {
        struct Job *notified;
        notified = get_job(p->notify_errorlevel_to[i]);
        if (notified) {
            notified->dependency_errorlevel += abs(p->result.errorlevel);
        }
    }
}

/* jobid is input/output. If the input is -1, it's changed to the jobid
 * removed */
static void s_send_removejob_nok(int s, char const *msg) {
    struct Msg m = default_msg();
    m.type = REMOVEJOB_NOK;
    m.u.size = (int)strlen(msg) + 1;
    send_msg(s, &m);
    send_bytes(s, msg, m.u.size);
}

int s_remove_job(int s, int *jobid, struct User *client,
                 const struct WorkTreeAuth *auth) {
    struct Job *p = 0;
    struct Msg m = default_msg();
    int in_active = 1; /* 1 = active_jobs, 0 = finished_jobs */
    int remove_idx = -1;
    char wterr[256];

    if (client == NULL) {
        snprintf(buff, 255, "invalid user in job removal.\n");
        s_send_removejob_nok(s, buff);
        return 0;
    }

    if (*jobid == -1) {
        /* Find the last job added */
        size_t an = vec_size(&active_jobs);
        if (an > 0) {
            remove_idx = (int)(an - 1);
            p = (struct Job *)vec_get(&active_jobs, (size_t)remove_idx);
            in_active = 1;
        } else {
            size_t fn = vec_size(&finished_jobs);
            if (fn > 0) {
                remove_idx = (int)(fn - 1);
                p = (struct Job *)vec_get(&finished_jobs, (size_t)remove_idx);
                in_active = 0;
            }
        }
    } else {
        remove_idx = findjob_idx(*jobid);
        if (remove_idx >= 0) {
            p = (struct Job *)vec_get(&active_jobs, (size_t)remove_idx);
            in_active = 1;
        } else {
            remove_idx = find_finished_idx(*jobid);
            if (remove_idx >= 0) {
                p = (struct Job *)vec_get(&finished_jobs, (size_t)remove_idx);
                in_active = 0;
            }
        }
    }

    if (p == NULL || (client != USER(0) && p->user != client)) {
        if (*jobid == -1) {
            snprintf(buff, 255, "The last job cannot be removed.\n");
        } else {
            snprintf(buff, 255, "The job %i is not in queue.\n", *jobid);
        }
        s_send_removejob_nok(s, buff);
        return 0;
    }

    /* The work-tree boundary is enforced here, in the scheduler core, so every
     * removal path (including -r without an id) goes through the same check.
     * REMOVEJOB_NOK is printed by the client with an "Error: " prefix, so drop
     * the one the shared helper adds to avoid "Error: Error: ...". */
    if (!work_tree_job_allowed(p, client, auth, wterr, sizeof(wterr))) {
        const char *msg = wterr;
        if (strncmp(msg, "Error: ", 7) == 0)
            msg += 7;
        s_send_removejob_nok(s, msg);
        return 0;
    }

    if (p->state == RUNNING || p->state == PAUSE) {
        if (*jobid == -1)
            snprintf(buff, 255, "Running job of last job is removed.\n");
        else
            snprintf(buff, 255, "Running job [%i] PID: %d by `%s` is removed.\n",
                     *jobid, p->pid, p->user->name);
        s_send_removejob_nok(s, buff);
        return 0;
    }

    if (p->state == ABNORMAL) {
        if (*jobid == -1)
            snprintf(buff, 255, "Last job is abnormal.\n");
        else
            snprintf(buff, 255, "Abnormal job [%i] PID: %d by `%s` (use local-tasker -k to kill).\n",
                     *jobid, p->pid, p->user->name);
        s_send_removejob_nok(s, buff);
        return 0;
    }

    *jobid = p->jobid;
    delete_DB(p->jobid, "Jobs");
    p->state = FINISHED;
    p->result.errorlevel = -1;
    notify_errorlevel(p);

    /* Remove from the appropriate vec */
    if (in_active) {
        vec_remove(&active_jobs, (size_t)remove_idx);
        /* PAUSE jobs were running — preserve them in the finished queue.
           QUEUED/LOCKED jobs never ran, just free them. */
        if (p->pid != 0) {
            /* Finalize pause timing so work/pause duration display is correct */
            if (p->info.pause_time != 0) {
                p->info.pause_duration += get_monotonic_sec() - p->info.pause_time;
                p->info.pause_time = 0;
            }
            pinfo_set_end_time(&p->info);
            free_cores(p);
            cgroups_clean_job(p);
#ifdef LT_CPU_BIND
            if (p->cpu_alloc) {
                cpu_bind_free((struct CpuAlloc *)p->cpu_alloc);
                p->cpu_alloc = NULL;
            }
            if (cpu_bind_defrag_enabled())
                cpu_bind_defrag_start();
#endif
#ifdef LT_GPU
            /* Removing a job that had started: release its GPU accounting and
             * persist the terminal state/max usage before archiving it. */
            if (p->gpu != NULL) {
                gpu_job_release(p);
                gpu_db_upsert(p);
            }
#endif
            new_finished_job(p);
        } else {
            /* Never started (queued): destroy_job() deletes its GPU DB row. */
            destroy_job(p);
        }
    } else {
        vec_remove(&finished_jobs, (size_t)remove_idx);
        delete_DB(p->jobid, "Finished");
        destroy_job(p);
    }

    /* A destroyed queued job is gone for waiters; a paused job moved to the
     * finished list is reported with its terminal state. */
    check_notify_list(*jobid);

    m.type = REMOVEJOB_OK;
    send_msg(s, &m);
    return 1;
}

void s_send_newjob_ok(int socket, int jobid) {
    struct Msg m = default_msg();
    m.type = NEWJOB_OK;
    m.jobid = jobid;
    send_msg(socket, &m);
}

struct Job *get_job(int jobid) {
    struct Job *j;

    j = findjob(jobid);
    if (j != NULL) {
        return j;
    }

    j = find_finished_job(jobid);

    if (j != NULL) {
        return j;
    }

    return 0;
}

int safe_pause_job(struct Job *p) {
    cgroups_freeze_job(p);
    free_cores(p);
#ifdef LT_CPU_BIND
    if (p->cpu_alloc) {
        cpu_bind_free((struct CpuAlloc *)p->cpu_alloc);
        p->cpu_alloc = NULL;
    }
#endif
    pause_job_config(p);
    return 0;
    /*
    kill(p->pid, SIGSTOP);
    kill_pids(p->pid, SIGSTOP, NULL);
    usleep(10000);
    if (is_sleep(p) == 1) {
        free_cores(p);
        pause_job_config(p);
        return 0;
    } else {
        kill_pids(p->pid, SIGCONT, NULL);
        return 1;
    }
    */
}

/* Don't complain, if the socket doesn't exist */
void destroy_finished_job(struct Job *j) {
    int idx = find_finished_idx(j->jobid);
    if (idx < 0)
        error("Cannot destroy the expected job %i", j->jobid);
    vec_remove(&finished_jobs, (size_t)idx);
    destroy_job(j);
}

/* Candidate for requeueing when --reset-slots lowers the service-wide slot
 * limit. Priority: shorter running time first, then larger slot usage, then
 * lower jobid for determinism. */
struct ResetCandidate {
    struct Job *job;
    int slots;
    time_t runtime;
    int jobid;
};

static int reset_cand_cmp(const void *pa, const void *pb) {
    const struct ResetCandidate *a = (const struct ResetCandidate *)pa;
    const struct ResetCandidate *b = (const struct ResetCandidate *)pb;
    if (a->runtime < b->runtime) return -1;
    if (a->runtime > b->runtime) return 1;
    if (a->slots > b->slots) return -1;
    if (a->slots < b->slots) return 1;
    if (a->jobid < b->jobid) return -1;
    if (a->jobid > b->jobid) return 1;
    return 0;
}

static int reset_int_cmp_asc(const void *pa, const void *pb) {
    int a = *(const int *)pa;
    int b = *(const int *)pb;
    return (a > b) - (a < b);
}

static int reset_slot_value_index(const int *values, int n, int value) {
    int lo = 0;
    int hi = n - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (values[mid] == value) return mid;
        if (values[mid] < value) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* Sum of the r largest values still present in the frequency table. */
static long long reset_top_r_sum(const int *values, const int *counts,
                                 int nvalues, int r) {
    long long sum = 0;
    for (int i = nvalues - 1; i >= 0 && r > 0; --i) {
        int take = counts[i] < r ? counts[i] : r;
        sum += (long long)take * values[i];
        r -= take;
    }
    return sum;
}

/* Choose running jobs to requeue so that their slots cover `excess`, pausing
 * as few jobs as possible. Among solutions with the minimum job count, prefer
 * the lexicographically earliest subset in priority order (shorter runtime,
 * larger slots). The minimum count is first found from the largest slot
 * counts; a greedy selection with a suffix feasibility check then yields the
 * preferred subset of that size. This naturally picks a single job whenever
 * one job can cover the excess. */
static int select_reset_jobs(struct Job **out, int max_out, int excess) {
    if (excess <= 0 || max_out <= 0) return 0;

    size_t n = vec_size(&active_jobs);
    struct ResetCandidate *cand =
        (struct ResetCandidate *)calloc(n > 0 ? n : 1, sizeof(*cand));
    if (cand == NULL) return 0;

    int m = 0;
    for (size_t i = 0; i < n && m < max_out; ++i) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state != RUNNING) continue;
#ifdef LT_GPU
        /* GPU jobs keep their GPU reservation on pause; they never take part
         * in slot-limit requeue selection. */
        if (s_job_is_gpu(p)) continue;
#endif
        cand[m].job = p;
        cand[m].slots = normalize_num_slots(p->num_slots);
        cand[m].runtime = get_work_time_by_job(p);
        cand[m].jobid = p->jobid;
        m++;
    }
    if (m == 0) {
        free(cand);
        return 0;
    }

    qsort(cand, (size_t)m, sizeof(*cand), reset_cand_cmp);

    int *values = (int *)malloc((size_t)m * sizeof(int));
    int *counts = (int *)calloc((size_t)m, sizeof(int));
    if (values == NULL || counts == NULL) {
        free(values);
        free(counts);
        free(cand);
        return 0;
    }

    for (int i = 0; i < m; ++i) values[i] = cand[i].slots;
    qsort(values, (size_t)m, sizeof(int), reset_int_cmp_asc);
    int nvalues = 0;
    for (int i = 0; i < m; ++i) {
        if (nvalues == 0 || values[i] != values[nvalues - 1])
            values[nvalues++] = values[i];
    }
    for (int i = 0; i < m; ++i) {
        int idx = reset_slot_value_index(values, nvalues, cand[i].slots);
        if (idx >= 0) counts[idx]++;
    }

    /* Minimum number of jobs whose slots can cover the excess. */
    long long acc = 0;
    int minimum = 0;
    for (int i = nvalues - 1; i >= 0 && acc < excess; --i) {
        int available = counts[i];
        while (available > 0 && acc < excess) {
            acc += values[i];
            minimum++;
            available--;
        }
    }
    if (minimum == 0) {
        free(values);
        free(counts);
        free(cand);
        return 0;
    }

    int picked = 0;
    int remaining = minimum;
    long long selected_sum = 0;
    for (int i = 0; i < m && remaining > 0 && selected_sum < excess; ++i) {
        /* counts now describes the suffix after i. */
        int idx = reset_slot_value_index(values, nvalues, cand[i].slots);
        if (idx >= 0 && counts[idx] > 0) counts[idx]--;

        long long need = (long long)excess - selected_sum;
        int take = 0;
        if ((long long)cand[i].slots >= need) {
            take = 1;
        } else if (remaining > 1) {
            long long best_rest =
                reset_top_r_sum(values, counts, nvalues, remaining - 1);
            if (selected_sum + (long long)cand[i].slots + best_rest >= excess)
                take = 1;
        }
        if (take) {
            if (picked < max_out) out[picked++] = cand[i].job;
            selected_sum += cand[i].slots;
            remaining--;
        }
    }

    free(values);
    free(counts);
    free(cand);
    return picked;
}

/* Root-only --reset-slots N: set the service-wide limit (N >= 0) and, if the
 * currently running jobs occupy more slots than the new limit, requeue the
 * minimum number of RUNNING jobs needed to fit, preferring shorter-running
 * jobs with larger slot usage. Requeued jobs are moved to the tail of the
 * queue exactly like `local-tasker --requeue`. */
void s_reset_slots(int s, int new_max_slots) {
    if (new_max_slots < 0) {
        if (s > 0) send_list_line(s, "Error: --reset-slots requires N >= 0\n");
        return;
    }

    /* Synchronise accounting and reap any already-finished work first. */
    s_update_slots_usage();
    max_slots = new_max_slots;

    if (s > 0) {
        snprintf(buff, 255, "Reset the number of slots: %d\n", max_slots);
        send_list_line(s, buff);
    }

    int excess = busy_slots - max_slots;
    if (excess > 0) {
        size_t n = vec_size(&active_jobs);
        struct Job **selected = NULL;
        int count = 0;
        if (n > 0) {
            selected = (struct Job **)calloc(n, sizeof(*selected));
            if (selected != NULL)
                count = select_reset_jobs(selected, (int)n, excess);
        }

        for (int i = 0; i < count; ++i) {
            struct Job *p = selected[i];
            int jobid = p->jobid;
            int slots = p->num_slots;
            time_t runtime = get_work_time_by_job(p);

            s_relegate_job(p);

            /* Move to the tail of the queue, like --requeue. */
            int idx = findjob_idx(jobid);
            if (idx >= 0) {
                vec_remove(&active_jobs, (size_t)idx);
                vec_push(&active_jobs, p);
                movebottom_DB(jobid);
            }
            if (s > 0) {
                snprintf(buff, 255,
                         "Job [%d] requeued (slots=%d, runtime=%lds)\n",
                         jobid, slots, (long)runtime);
                send_list_line(s, buff);
            }
        }
        free(selected);
    }

    s_update_slots_usage();
}

/* This is called when a job finishes */
void s_set_max_slots(int s, int new_max_slots) {
    if (new_max_slots > 0) {
        max_slots = new_max_slots;
    } else {
        warning("Received new_max_slots=%i", new_max_slots);
    }
    if (s > 0) {
        snprintf(buff, 255, "Reset the number of slots: %d\n", max_slots);
        send_list_line(s, buff);
    }
}

void s_get_max_slots(int s) {
    struct Msg m = default_msg();

    /* Message */
    m.type = GET_MAX_SLOTS_OK;
    m.u.max_slots = max_slots;

    send_msg(s, &m);
}

/* move jobid upto the top of list */
void s_move_urgent(int s, int jobid, struct User *user,
                   const struct WorkTreeAuth *auth) {
    struct Job *p = 0;
    char wterr[256];

    if (jobid == -1) {
        size_t an = vec_size(&active_jobs);
        if (an > 0) p = (struct Job *)vec_get(&active_jobs, an - 1);
    } else {
        int idx = findjob_idx(jobid);
        if (idx >= 0) p = (struct Job *)vec_get(&active_jobs, (size_t)idx);
    }

    if (p == 0 || vec_size(&active_jobs) == 0) {
        snprintf(buff, 255, "The job %i cannot be urged.\n", jobid);
        send_list_line(s, buff);
        return;
    }

    if (!work_tree_job_allowed(p, user, auth, wterr, sizeof(wterr))) {
        send_list_line(s, wterr);
        return;
    }

    /* Move to front of vec */
    int idx = findjob_idx(jobid);
    if (idx < 0) {
        snprintf(buff, 255, "The job %i cannot be urged.\n", jobid);
        send_list_line(s, buff);
        return;
    }
    struct Job *p_moved = (struct Job *)vec_remove(&active_jobs, (size_t)idx);
    vec_insert(&active_jobs, 0, p_moved);
    movetop_DB(jobid);
    /* send_urgent_ok inline */
    {
        struct Msg m = default_msg();
        m.type = URGENT_OK;
        send_msg(s, &m);
    }
}

void s_swap_jobs(int s, int jobid1, int jobid2, struct User *user,
                 const struct WorkTreeAuth *auth) {
    int idx1 = findjob_idx(jobid1);
    int idx2 = findjob_idx(jobid2);
    char wterr[256];

    if (idx1 < 0 || idx2 < 0) {
        snprintf(buff, 255, "The jobs %i and %i cannot be swapped.\n", jobid1, jobid2);
        send_list_line(s, buff);
        return;
    }

    struct Job *p1 = (struct Job *)vec_get(&active_jobs, (size_t)idx1);
    struct Job *p2 = (struct Job *)vec_get(&active_jobs, (size_t)idx2);

    /* Swapping reorders the queue: both jobs must be inside the caller's
     * work-tree boundary, not just one of them. */
    if (!work_tree_job_allowed(p1, user, auth, wterr, sizeof(wterr))
        || !work_tree_job_allowed(p2, user, auth, wterr, sizeof(wterr))) {
        send_list_line(s, wterr);
        return;
    }

    vec_set(&active_jobs, (size_t)idx1, p2);
    vec_set(&active_jobs, (size_t)idx2, p1);
    swap_DB(jobid1, jobid2);
    /* send_swap_jobs_ok inline */
    {
        struct Msg m = default_msg();
        m.type = SWAP_JOBS_OK;
        send_msg(s, &m);
    }
}

static void dump_job_struct(FILE *out, const struct Job *p) {
    fprintf(out, "  new_job\n");
    fprintf(out, "    jobid %i\n", p->jobid);
    fprintf(out, "    command \"%s\"\n", p->command);
    fprintf(out, "    state %s\n", jstate2string(p->state));
    fprintf(out, "    result.errorlevel %i\n", p->result.errorlevel);
    fprintf(out, "    output_filename \"%s\"\n",
            p->output_filename ? p->output_filename : "NULL");
    fprintf(out, "    store_output %i\n", p->store_output);
    fprintf(out, "    pid %i\n", p->pid);
    fprintf(out, "    should_keep_finished %i\n", p->should_keep_finished);
}

void dump_jobs_struct(FILE *out) {
    size_t an = vec_size(&active_jobs);
    size_t fn = vec_size(&finished_jobs);
    size_t total = an + fn;
    size_t printed = 0;
    size_t limit = max_jobs > 0 ? (size_t)max_jobs : 200;

    fprintf(out, "New_jobs\n");

    for (size_t i = 0; i < an && printed < limit; i++, printed++)
        dump_job_struct(out, (const struct Job *)vec_get(&active_jobs, i));
    for (size_t i = 0; i < fn && printed < limit; i++, printed++)
        dump_job_struct(out, (const struct Job *)vec_get(&finished_jobs, i));

    if (printed < total)
        fprintf(out, "  ... omitted %zu jobs\n", total - printed);
}

void joblist_dump(int fd) {
    char *buffer;

    buffer = joblistdump_headers();
    write(fd, buffer, strlen(buffer));
    free(buffer);

    buffer = joblist_headers();
    write(fd, "# ", 2);
    write(fd, buffer, strlen(buffer));

    /* Show Finished jobs */
    size_t fn = vec_size(&finished_jobs);
    for (size_t i = 0; i < fn; i++) {
        struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
        buffer = joblist_line(p);
        write(fd, "# ", 2);
        write(fd, buffer, strlen(buffer));
        free(buffer);
    }

    write(fd, "\n", 1);

    /* Show Queued or Running jobs */
    size_t an = vec_size(&active_jobs);
    for (size_t i = 0; i < an; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        buffer = joblistdump_torun(p);
        write(fd, buffer, strlen(buffer));
        free(buffer);
    }
}

/* Remove orphaned QUEUED jobs whose client never reconnected after server restart.
   Called once ~30 minutes after server start via server_loop(). */
void s_cleanup_orphan_queued(void) {
    size_t n = vec_size(&active_jobs);
    int count = 0;
    for (size_t i = n; i > 0; i--) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i - 1);
        if (p->state == QUEUED && p->client_socket <= 0) {
            printf("orphan queued job %d removed (no reconnect within timeout)\n",
                   p->jobid);
            s_delete_job(p->jobid);
            count++;
        }
    }
    if (count > 0)
        printf("cleaned %d orphan queued jobs\n", count);
}
