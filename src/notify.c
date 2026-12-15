/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "main.h"
#include "vec.h"
#include "notify.h"
#include "jobs.h"
#include "error.h"

enum { NOTIFY_WAITJOB, NOTIFY_STATE };

struct Notify {
  int socket;
  int jobid;
  int mode; /* NOTIFY_WAITJOB (-w) or NOTIFY_STATE (--wait-time) */
  struct Notify *next;
};

static struct Notify *first_notify = 0;

static void send_waitjob_ok(int s, int errorlevel) {
  struct Msg m = default_msg();
  m.type = WAITJOB_OK;
  m.u.result.errorlevel = errorlevel;
  send_msg(s, &m);
}

/* `state` is an enum Jobstate value, or -1 when the job no longer exists. */
static void send_state_changed(int s, int jobid, int state, int failed) {
  struct Msg m = default_msg();
  m.type = STATE_CHANGED;
  m.jobid = jobid;
  m.u.state_info.state = (enum Jobstate)state;
  m.u.state_info.failed = failed;
  send_msg(s, &m);
}

static int job_has_notification(int jobid) {
  struct Notify *n;
  n = first_notify;
  while (n != 0) {
    if (n->jobid == jobid) return 1;
    n = n->next;
  }
  return 0;
}

static void add_to_notify_list(int s, int jobid, int mode) {
  struct Notify *new_entry;
  new_entry = (struct Notify *)malloc(sizeof(*new_entry));
  if (new_entry == NULL) {
    warning("Cannot allocate memory for a wait notification");
    return;
  }
  new_entry->socket = s;
  new_entry->jobid = jobid;
  new_entry->mode = mode;
  new_entry->next = 0;

  if (first_notify == 0) {
    first_notify = new_entry;
    return;
  }

  struct Notify *n = first_notify;
  while (n->next != 0) n = n->next;
  n->next = new_entry;
}

void s_remove_notification(int s) {
  struct Notify **pp = &first_notify;
  while (*pp != 0) {
    struct Notify *n = *pp;
    if (n->socket == s) {
      *pp = n->next;
      free(n);
      continue;
    }
    pp = &n->next;
  }
}

/* Called whenever a job's state changes. Legacy -w waiters are only released
 * on FINISHED/SKIPPED (or when the job disappears); --wait-time waiters get a
 * STATE_CHANGED message for every change and stay registered until a terminal
 * state or until the job is gone. */
void check_notify_list(int jobid) {
  struct Notify **pp, *n;
  struct Job *j;

  j = get_job(jobid);
  pp = &first_notify;
  while (*pp != 0) {
    n = *pp;
    if (n->jobid != jobid) {
      pp = &n->next;
      continue;
    }
    if (j == NULL) {
      /* The job disappeared from both active and finished lists (e.g. it
       * was removed while somebody was waiting). Never dereference NULL:
       * release the waiter and drop the notification. */
      if (n->mode == NOTIFY_STATE)
        send_state_changed(n->socket, jobid, -1, 0);
      else
        send_waitjob_ok(n->socket, -1);
      *pp = n->next;
      free(n);
      continue;
    }
    if (j->state == FINISHED || j->state == SKIPPED) {
      if (n->mode == NOTIFY_STATE)
        send_state_changed(n->socket, jobid, (int)j->state,
                           job_result_failed(j));
      else
        send_waitjob_ok(n->socket, j->result.errorlevel);
      *pp = n->next;
      free(n);
      continue;
    }
    if (n->mode == NOTIFY_STATE) {
      send_state_changed(n->socket, jobid, (int)j->state,
                         job_result_failed(j));
    }
    pp = &n->next;
  }

  if (j != NULL && (j->state == FINISHED || j->state == SKIPPED)
      && !job_has_notification(jobid) && !j->should_keep_finished) {
    destroy_finished_job(j);
  }
}

void s_wait_job(int s, int jobid) {
  struct Job *p = 0;

  if (jobid == -1) {
    extern vec_t active_jobs;
    size_t an = vec_size(&active_jobs);
    if (an > 0) {
      p = (struct Job *)vec_get(&active_jobs, an - 1);
    } else {
      size_t fn = vec_size(&finished_jobs);
      if (fn > 0) p = (struct Job *)vec_get(&finished_jobs, fn - 1);
    }
  } else {
    p = get_job(jobid);
  }

  if (p == 0) {
    snprintf(buff, 255, "The job %i cannot be waited.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  if (p->state == FINISHED || p->state == SKIPPED)
    send_waitjob_ok(s, p->result.errorlevel);
  else
    add_to_notify_list(s, p->jobid, NOTIFY_WAITJOB);
}

void s_wait_running_job(int s, int jobid) {
  struct Job *p = 0;

  if (jobid == -1) {
    extern vec_t active_jobs;
    if (busy_slots > 0) {
      if (vec_size(&active_jobs) == 0)
        error("Internal state WAITING, but no active job.");
      p = (struct Job *)vec_get(&active_jobs, 0);
    } else {
      size_t fn = vec_size(&finished_jobs);
      if (fn == 0) {
        send_list_line(s, "No jobs.\n");
        return;
      }
      p = (struct Job *)vec_get(&finished_jobs, fn - 1);
    }
  } else {
    p = get_job(jobid);
  }

  if (p == 0) {
    snprintf(buff, 255, "The job %i cannot be waited.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  if (p->state == FINISHED || p->state == SKIPPED)
    send_waitjob_ok(s, p->result.errorlevel);
  else
    add_to_notify_list(s, p->jobid, NOTIFY_WAITJOB);
}

/* --wait-time registration: always send the current state first (an immediate
 * snapshot also covers the race where the job finished before the waiter
 * connected), and only keep the connection registered while non-terminal. */
void s_wait_state(int s, int jobid) {
  struct Job *p;

  if (jobid == -1) {
    extern vec_t active_jobs;
    size_t an = vec_size(&active_jobs);
    if (an > 0)
      p = (struct Job *)vec_get(&active_jobs, an - 1);
    else {
      size_t fn = vec_size(&finished_jobs);
      p = fn > 0 ? (struct Job *)vec_get(&finished_jobs, fn - 1) : NULL;
    }
  } else {
    p = get_job(jobid);
  }

  if (p == NULL) {
    send_state_changed(s, jobid, -1, 0);
    return;
  }
  send_state_changed(s, p->jobid, (int)p->state, job_result_failed(p));
  if (p->state == FINISHED || p->state == SKIPPED)
    return;
  add_to_notify_list(s, p->jobid, NOTIFY_STATE);
}

void dump_notifies_struct(FILE *out) {
  const struct Notify *n;
  fprintf(out, "New_notifies\n");
  n = first_notify;
  while (n != 0) {
    fprintf(out, "  notify\n");
    fprintf(out, "    jobid %i\n", n->jobid);
    fprintf(out, "    socket \"%i\"\n", n->socket);
    n = n->next;
  }
}
