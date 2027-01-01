/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Server-side user management: suspend, resume, lock, hold, cont.
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "main.h"
#include "config.h"
#include "user.h"
#include "vec.h"
#include "server_user.h"
#include "jobs.h"
#include "runtime_limit.h"
#include "sqlite.h"
#include "utils.h"
#include "list.h"
#include "cgroups.h"
#include "notify.h"
#ifdef LT_GPU
#include "gpu.h"
#endif

void s_user_status_all(int s) {
  char buffer[256];
  char *extra;
  send_list_line(s, "-- Users ----------- \n");
  for (int i = 0; i < (int)vec_size(&users_vec); i++) {
    extra = USER(i)->locked != 0 ? "Locked" : "";
    if (USER(i)->max_slots == 0 && USER(i)->busy == 0)
      continue;
    snprintf(buffer, 256, "[%04d] %3d/%-4d Q:%-3d %16s Run. %2d %s\n",
             USER(i)->uid, USER(i)->busy, abs(USER(i)->max_slots), USER(i)->queue,
             USER(i)->name, USER(i)->jobs, extra);
    send_list_line(s, buffer);
  }
  snprintf(buffer, 256, "Service at UID:%d\n", server_uid);
  send_list_line(s, buffer);
}

void s_user_status(int s, struct User *u) {
  char buffer[256];
  char *extra = "";
  if (u->locked != 0)
    extra = "Locked";
  snprintf(buffer, 256, "[%04d] %3d/%-4d Q:%-3d %16s Run. %2d %s\n",
           u->uid, u->busy, abs(u->max_slots), u->queue,
           u->name, u->jobs, extra);
  send_list_line(s, buffer);
}

struct User *s_get_job_user(int jobid) {
  struct Job *p = get_job(jobid);
  if (p == NULL) return NULL;
  return p->user;
}

void s_refresh_users(int s) {
  char err[512];

  /* config_reload_users() validates the edited file before changing anything:
   * user sections may be reordered, added or edited, but no configured user
   * may disappear, and global settings are left at their startup values. */
  if (config_reload_users(err, sizeof(err)) != 0) {
    snprintf(buff, 255, "Error: refresh config rejected: %s\n", err);
    send_list_line(s, buff);
    return;
  }

  /* read_user_file() only adds to / updates users_vec; it never removes a
   * user, so the live table stays a superset of the configured users. */
  read_user_file(NULL);
#ifdef LT_GPU
  /* Re-resolve per-user GPU memory quotas from the freshly loaded users. */
  gpu_user_quota_load_all();
#endif
  send_list_line(s, "refresh the list success!\n");
  s_update_slots_usage();
}

void s_suspend_user_all(int s, struct User *actor,
                        const struct WorkTreeAuth *auth) {
  for (int i = 1; i < (int)vec_size(&users_vec); i++)
    s_suspend_user(s, USER(i), actor, auth);
}

void s_resume_user_all(int s, struct User *actor,
                       const struct WorkTreeAuth *auth) {
  for (int i = 1; i < (int)vec_size(&users_vec); i++)
    s_resume_user(s, USER(i), actor, auth);
}

void s_resume_user(int s, struct User *u, struct User *actor,
                   const struct WorkTreeAuth *auth) {
  u->max_slots = abs(u->max_slots);
  u->locked = 0;

  size_t n = vec_size(&active_jobs);
  char wterr[256];
  for (size_t i = 0; i < n; i++) {
    struct Job *p = (struct Job *)vec_get(&active_jobs, i);
    if (p->user == u && p->state == PAUSE
        && work_tree_job_allowed(p, actor, auth, wterr, sizeof(wterr))) {
      if (p->pid != 0) config_running(p);
    }
  }
  snprintf(buff, 255, "Resume user: [%04d] %-20s\n", u->uid, u->name);
  send_list_line(s, buff);
}

void s_suspend_user(int s, struct User *u, struct User *actor,
                    const struct WorkTreeAuth *auth) {
  u->max_slots = -abs(u->max_slots);
  u->locked = 1;

  size_t n = vec_size(&active_jobs);
  char wterr[256];
  for (size_t i = 0; i < n; i++) {
    struct Job *p = (struct Job *)vec_get(&active_jobs, i);
    if (p->user == u && p->state == RUNNING
        && work_tree_job_allowed(p, actor, auth, wterr, sizeof(wterr))) {
      if (p->pid != 0) {
        safe_pause_job(p);
        p->state = PAUSE;
#ifdef LT_GPU
        /* Pausing keeps the GPU reservation; persist the PAUSE state. */
        if (p->gpu != NULL)
          gpu_db_upsert(p);
#endif
        check_notify_list(p->jobid);
      } else {
        const char *label = "(...)";
        if (p->label != NULL) label = p->label;
        snprintf(buff, 255, "Error in stop %s [%d] %s | %s\n",
                 u->name, p->jobid, label, p->command);
        send_list_line(s, buff);
      }
    }
  }

  snprintf(buff, 255, "Suspend user: [%04d] %-20s\n", u->uid, u->name);
  send_list_line(s, buff);
  s_update_slots_usage();
}

int s_check_locker(struct User *u) {
  time_t dt = get_monotonic_sec() - locker_time;
  int res;
  if (user_locker != NULL && dt > 30)
    user_locker = NULL;

  if (user_locker == NULL)
    res = 0;
  else if (user_locker == u)
    res = 0;
  else
    res = 1;
  return res;
}

void s_lock_server(int s, struct User *u) {
  if (u->uid == 0) {
    s_update_slots_usage();
    user_locker = USER(0);
    locker_time = get_monotonic_sec();
    snprintf(buff, 255, "lock the local-tasker server by Root\n");
  } else {
    if (user_locker == NULL) {
      user_locker = u;
      locker_time = get_monotonic_sec();
      snprintf(buff, 255, "lock the local-tasker server by [%d] `%s`\n",
               user_locker->uid, u->name);
    } else {
      if (user_locker == u) {
        snprintf(buff, 255,
                 "The local-tasker server has already been locked by [%d] `%s`\n",
                 user_locker->uid, user_locker->name);
      } else {
        snprintf(buff, 255,
                 "Error: the local-tasker server has already been locked by other user [%d] `%s`\n",
                 user_locker->uid, user_locker->name);
      }
    }
  }
  send_list_line(s, buff);
}

void s_unlock_server(int s, struct User *u) {
  if (user_locker == NULL) {
    snprintf(buff, 255, "The local-tasker server has already been unlocked\n");
  } else {
    if (u->uid == 0) {
      user_locker = NULL;
      snprintf(buff, 255, "Unlock the local-tasker server by Root\n");
    } else {
      if (user_locker == u) {
        user_locker = NULL;
        snprintf(buff, 255, "Unlock the local-tasker server by [%d] `%s`\n",
                 u->uid, u->name);
      } else {
        snprintf(buff, 255,
                 "Error: the local-tasker server locked by other user cannot be unlocked by [%d] `%s`\n",
                 u->uid, u->name);
      }
    }
  }
  send_list_line(s, buff);
}

static void s_lock_queue(struct Job *p) {
  if (p->state == QUEUED) {
    p->user->queue--;
    p->state = LOCKED;
    set_state_DB(p->jobid, LOCKED);
#ifdef LT_GPU
    if (p->gpu != NULL)
      gpu_db_upsert(p);
#endif
    check_notify_list(p->jobid);
  }
}

static void s_unlock_queue(struct Job *p) {
  if (p->state == LOCKED) {
    p->user->queue++;
    p->state = QUEUED;
    set_state_DB(p->jobid, QUEUED);
#ifdef LT_GPU
    if (p->gpu != NULL)
      gpu_db_upsert(p);
#endif
    check_notify_list(p->jobid);
  }
}

void s_hold_job(int s, int jobid, struct User *u,
                const struct WorkTreeAuth *auth) {
  char wterr[256];
  if (u->max_slots < 0) {
    snprintf(buff, 255, "Error: The owner `%s` is locked\n", u->name);
    send_list_line(s, buff);
    return;
  }
  struct Job *p = findjob(jobid);
  if (p == 0) {
    snprintf(buff, 255, "Error: cannot find job [%d]\n", jobid);
    send_list_line(s, buff);
    return;
  }

  /* Work-tree permission is checked in the scheduler, before any state or
   * ownership branch, so no pause path can skip it. */
  if (!work_tree_job_allowed(p, u, auth, wterr, sizeof(wterr))) {
    send_list_line(s, wterr);
    return;
  }

  if (p->state == QUEUED) {
    if (p->user == u || u->uid == 0) {
      snprintf(buff, 255, "The queued job [%d] is hold on.\n", jobid);
      s_lock_queue(p);
      send_list_line(s, buff);
      return;
    } else {
      snprintf(buff, 255, "Cannot hold on the queued job [%d].\n", jobid);
      send_list_line(s, buff);
      return;
    }
  }

  if (p->state == LOCKED) {
    snprintf(buff, 255, "The queued job [%d] is already in locked.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  if (p->state == PAUSE) {
    /* wall_time < 0 means it's a "timeout wait" (resume failed due to slots),
       not a true user pause. Allow converting to a proper user pause. */
    if (p->wall_time < 0) {
      p->wall_time = i64abs(p->wall_time);
      update_field_int64("Jobs", p->jobid, "wall_time", p->wall_time);
      snprintf(buff, 255, "To pause job [%d] successfully (was timeout wait)!\n", jobid);
      send_list_line(s, buff);
      return;
    }
    snprintf(buff, 255, "The job [%d] is already in PAUSE.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  if (p->pid != 0 && (p->user == u || u->uid == 0)) {
    if (safe_pause_job(p) == 0) {
      p->state = PAUSE;
#ifdef LT_GPU
      /* Pausing a GPU job must not release its GPU reservation or user
       * quota; only persist the new state. */
      if (p->gpu != NULL)
        gpu_db_upsert(p);
#endif
      check_notify_list(p->jobid);
#ifdef LT_DEBUG_BUILD
      /* The debug build compiles out the cgroup freezer, so the process is
       * still running: say so instead of claiming a real pause. */
      snprintf(buff, 255,
               "Job [%d] marked PAUSE, but this is a debug build: the cgroup "
               "freezer is disabled, so the process is NOT actually stopped.\n",
               jobid);
#else
      snprintf(buff, 255, "To pause job [%d] successfully!\n", jobid);
#endif
    } else {
      snprintf(buff, 255, "Error: cannot pause job [%d] using kill SIGSTOP\n", jobid);
    }
  } else {
    snprintf(buff, 255, "Error: cannot pause job [%d]\n", jobid);
  }
  send_list_line(s, buff);
}

void s_cont_job(int s, int jobid, struct User *u,
                const struct WorkTreeAuth *auth) {
  char wterr[256];
  s_update_slots_usage();
  if (u->max_slots < 0) {
    snprintf(buff, 255, "Error: The owner `%s` is locked\n", u->name);
    send_list_line(s, buff);
    return;
  }
  struct Job *p = findjob(jobid);
  if (p == 0) {
    snprintf(buff, 255, "Error: cannot find job [%d]\n", jobid);
    send_list_line(s, buff);
    return;
  }

  if (!work_tree_job_allowed(p, u, auth, wterr, sizeof(wterr))) {
    send_list_line(s, wterr);
    return;
  }

  if (p->state == LOCKED) {
    if (p->user == u || u->uid == 0) {
      snprintf(buff, 255, "The locked job [%d] is in queue.\n", jobid);
      s_unlock_queue(p);
      send_list_line(s, buff);
      return;
    } else {
      snprintf(buff, 255, "Cannot unlock the locked job [%d].\n", jobid);
      send_list_line(s, buff);
      return;
    }
  }

  if (p->state == QUEUED) {
    snprintf(buff, 255, "The job [%d] is already in queue.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  p->wall_time = i64abs(p->wall_time);
  if (p->state == RUNNING) {
    if (is_sleep(p) == 0) {
      snprintf(buff, 255, "job [%d] is already in RUNNING.\n", jobid);
    } else {
      cgroups_thaw_job(p);
#ifdef LT_GPU
      if (p->gpu != NULL)
        gpu_db_upsert(p);
#endif
      snprintf(buff, 255, "job [%d] is continued.\n", jobid);
    }
  } else {
    if (p->pid != 0 && (p->user == u || u->uid == 0)) {
      int num_slots = p->num_slots;
      /* max_slots <= 0 means unlimited (root): a plain comparison would
       * refuse to resume its jobs. */
      if ((u->max_slots <= 0 || u->busy + num_slots <= u->max_slots) &&
          busy_slots + num_slots <= max_slots) {
        if (config_running(p))
          printf("Cannot set Job %i as RUNNING", p->jobid);
        snprintf(buff, 255, "To rerun job [%d] successfully!\n", jobid);
      } else {
#ifdef LT_GPU
        /* GPU jobs do not participate in timeout-requeue waiting: keep them
         * in PAUSE (GPU reservation retained) and let the user retry --cont
         * once CPU slots are free. */
        if (p->gpu != NULL && p->gpu->is_gpu) {
          snprintf(buff, 255,
                   "Not enough slots for GPU job [%d]; job remains paused\n",
                   jobid);
          send_list_line(s, buff);
          return;
        }
#endif
        snprintf(buff, 255, "Not enough slots for job [%d], set as time-out wait\n", jobid);
        p->wall_time = -i64abs(p->wall_time);
        update_field_int64("Jobs", p->jobid, "wall_time", p->wall_time);
      }
#ifdef LT_GPU
      /* GPU allocation stays charged across PAUSE/CONT; sync state/wall_time
       * for the GPU job (config_running may already have done so). */
      if (p->gpu != NULL)
        gpu_db_upsert(p);
#endif
    } else {
      snprintf(buff, 255, "Error: cannot rerun job [%d]\n", jobid);
    }
  }
  send_list_line(s, buff);
}

void s_requeue_job(int s, int jobid, struct User *u,
                   const struct WorkTreeAuth *auth) {
  char wterr[256];
  struct Job *p = findjob(jobid);
  if (p == NULL) {
    snprintf(buff, 255, "Error: cannot find job [%d]\n", jobid);
    send_list_line(s, buff);
    return;
  }
  if (p->user != u && u->uid != 0) {
    snprintf(buff, 255, "Error: job [%d] belongs to another user\n", jobid);
    send_list_line(s, buff);
    return;
  }
  if (!work_tree_job_allowed(p, u, auth, wterr, sizeof(wterr))) {
    send_list_line(s, wterr);
    return;
  }
  if (p->state != RUNNING && p->state != PAUSE) {
    snprintf(buff, 255, "Error: job [%d] is not running or paused\n", jobid);
    send_list_line(s, buff);
    return;
  }
#ifdef LT_GPU
  /* GPU jobs do not take part in requeue; their GPU reservation is kept for
   * the whole lifetime of the job instead. */
  if (p->gpu != NULL && p->gpu->is_gpu) {
    snprintf(buff, 255, "Error: GPU jobs cannot be requeued\n");
    send_list_line(s, buff);
    return;
  }
#endif

  s_relegate_job(p);

  /* Move to end of queue */
  int idx = findjob_idx(jobid);
  if (idx >= 0) {
    vec_remove(&active_jobs, (size_t)idx);
    vec_push(&active_jobs, p);
    movebottom_DB(p->jobid);
  }

  snprintf(buff, 255, "Job [%d] requeued\n", jobid);
  send_list_line(s, buff);
}
