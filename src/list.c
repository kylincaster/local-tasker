/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "main.h"
#include "user.h"
#include "list.h"
#include "jobs.h"
#include "runtime_limit.h"
#include "cgroups.h"
#include "error.h"
#include "config.h"
#include "gpu.h"

/* return 0 for running and 1 for sleep and -1 for error */
int is_sleep(const struct Job* p) {
    int pid = p->pid;  
    if (pid <= 0) return -1;
    if (cgroups_is_frozen(p) == 1) {
      return 1;
    }

    char filename[256];
    char status;

    snprintf(filename, sizeof(filename), "/proc/%d/stat", pid);

    FILE *fp = fopen(filename, "r");
    if (!fp) {
        return -1;
    }

    int ret = fscanf(fp, "%*d (%*[^)]) %c", &status);

    fclose(fp);

    if (ret != 1) {
        return -1;
    }

    return (status == 'T' || status == 't');
}

/* Copy at most `len` characters of `line` into a fresh allocation, appending
 * "..." when truncation happened. `len` is clamped so the truncation always has
 * room for the marker plus the terminating NUL; NULL is treated as "". */
static char *shorten(const char *line, int len) {
  size_t slen;
  char *newline;

  if (line == NULL)
    line = "";
  if (len < 5)
    len = 5;
  slen = strlen(line);
  newline = (char *)malloc((size_t)len + 1);
  if (newline == NULL)
    error("Malloc for shorten(%i) failed.\n", len);
  if (slen <= (size_t)len) {
    memcpy(newline, line, slen + 1);
  } else {
    memcpy(newline, line, (size_t)len - 4);
    memcpy(newline + (size_t)len - 4, "...", 4); /* marker + NUL */
  }
  return newline;
}

char *joblistdump_headers() {
  char *line;

  line = malloc(600);
  snprintf(line, 600,
           "#!/bin/sh\n# - LocalTasker (local-tasker) job dump\n"
           "# This file has been created because a SIGTERM killed\n"
           "# your queue server.\n"
           "# The finished commands are listed first.\n"
           "# The commands running or to be run are stored as you would\n"
           "# probably run them. Take care - some quotes may have got"
           " broken\n\n");

  return line;
}

char *joblist_headers() {
  char *line;
  char extra[100] = "";
  if (user_locker != NULL) {
    time_t dt = get_monotonic_sec() - locker_time;
    time_repr_t r = format_time(dt);

    snprintf(extra, 100, "Locked by `%s` for %3.2f%c.",
             user_locker->name, r.value, r.unit);
  }

  const char *gpu_suffix = "";
#ifdef LT_GPU
  char gpu_status[GPU_MAX_DEVICES * 8 + 32];
  char gpu_buf[GPU_MAX_DEVICES * 8 + 32];
  if (gpu_format_status(gpu_status, sizeof(gpu_status))) {
    snprintf(gpu_buf, sizeof(gpu_buf), " %s", gpu_status);
    gpu_suffix = gpu_buf;
  }
#endif

  const char *service_name = config_global()->service_name;
  size_t line_size = 512 + strlen(service_name) + strlen(extra)
                     + strlen(gpu_suffix);
  line = malloc(line_size);
  if (line == NULL)
    error("Malloc for joblist_headers failed.\n");
  snprintf(line, line_size,
           "[%s]%s\n%-5s %-9s %-6s %-7s %-10s %7s  %-20s  Log [run=%i/%i %.2f%%] %s\n",
           service_name, gpu_suffix,
           "ID", "State", "Proc.", "User", "Label", "Time", "Command",
           busy_slots, max_slots,
           max_slots > 0 ? 100.0 * busy_slots / max_slots : 0.0, extra);
  return line;
}

static int max(int a, int b) { return a > b ? a : b; }

/* The list marks a work-tree-tagged job with a trailing '#'. The value of the
 * tag is never shown: it is a permission token, not a label. */
static void format_job_id(const struct Job *p, char *buf, size_t size) {
  if (work_tree_job_has_tag(p))
    snprintf(buf, size, "%d#", p->jobid);
  else
    snprintf(buf, size, "%d", p->jobid);
}

/* The user-facing state name lives in jobs.c so that -l, -s, -i and the JSON
 * export all agree: a FINISHED job with a non-zero exit status is "failed". */
static const char* jstate2string_result(const struct Job* p) {
  return jstate2string_user(p);
}

static const char *ofilename_shown(const struct Job *p) {
  const char *output_filename;

  /* Scheduled/delayed job: show start time + remaining */
  if (p->schedule_time > 0 && p->state == QUEUED) {
      static char timebuf[96];
      time_t now = get_monotonic_sec();
      time_t boot = time(NULL) - now;
      time_t wall = p->schedule_time + boot;
      struct tm *tm = localtime(&wall);
      char datebuf[64];
      strftime(datebuf, sizeof(datebuf), "%c", tm);
      time_t left = p->schedule_time - now;
      if (left > 0) {
          time_repr_t r = format_time(left);
          snprintf(timebuf, sizeof(timebuf), "Run at %s, after %.2f%c",
                   datebuf, r.value, r.unit);
      } else {
          snprintf(timebuf, sizeof(timebuf), "Run at %s", datebuf);
      }
      return timebuf;
  }

  if (p->state == SKIPPED) {
    output_filename = "(no output)";
  } else if (p->store_output) {
    if (p->state == QUEUED) {
      output_filename = "(file)";
    } else {
      if (p->output_filename == 0)
        /* This may happen due to concurrency
         * problems */
        output_filename = "(...)";
      else
        output_filename =
            p->output_filename; // shorten(p->output_filename, 20);
    }
  } else
    output_filename = "stdout";

  return output_filename;
}

/* Build the dependency prefix into a bounded buffer. The dependency list comes
 * from the client, so its length must never be trusted to fit in a fixed-size
 * stack buffer. */
static void format_dependstr(const struct Job *p, char *buf, size_t size,
                             int with_amp) {
  size_t pos;
  int i;

  if (size == 0)
    return;

  if (p->depend_on == NULL || p->depend_on_size <= 0) {
    snprintf(buf, size, "%s", with_amp ? "[]&&" : "[]");
    return;
  }

  pos = (size_t)snprintf(buf, size, "[");
  if (pos >= size)
    pos = size - 1;

  for (i = 0; i < p->depend_on_size; i++) {
    if (i > 0) {
      if (pos + 2 >= size)
        break;
      buf[pos++] = ',';
      buf[pos] = '\0';
    }
    if (pos + 8 >= size) {
      snprintf(buf + pos, size - pos, "...");
      pos = size - 1;
      break;
    }
    if (p->depend_on[i] == -1) {
      buf[pos++] = ' ';
      buf[pos] = '\0';
    } else {
      int n = snprintf(buf + pos, size - pos, "%i", p->depend_on[i]);
      if (n < 0)
        break;
      pos += (size_t)n;
      if (pos >= size) {
        pos = size - 1;
        break;
      }
    }
  }

  if (size > 4 && pos < size - 4)
    snprintf(buf + pos, size - pos, "%s", with_amp ? "]&& " : "]");
}

static char *print_noresult(const struct Job *p) {
  const char *jobstate;
  const char *output_filename;
  int maxlen;
  char *line;
  /* 20 chars should suffice for a string like "[int,int,..]&& " */
  char dependstr[1024] = "[]";
  int cmd_len;
  char *cmd;
  char jobid_buf[24];
  jobstate = jstate2string(p->state);
  format_job_id(p, jobid_buf, sizeof(jobid_buf));

  if (p->state == RUNNING) {
    if (p->pid == 0) {
      jobstate = "N/A";
    } else {
      if (is_sleep(p) == 1) {
        jobstate = "sleep  ";
      }
    }
  }

  if (p->state == PAUSE && is_sleep(p) == 1) {
    if (p->wall_time < 0) {
      jobstate = "requeue"; // PAUSE due to wall-time timeout, will retry
    } else {
      jobstate = "pause  "; // TODO delete this
    }
  }

  if (p->schedule_time > 0 && p->state == QUEUED)
      jobstate = "Wait   ";

  output_filename = ofilename_shown(p);

  char *uname = (p->user != NULL)
                    ? p->user->name : "???";
  const char *cmd_src = job_command_shown(p);
  maxlen = 4 + 1 + 10 + 1 + 20 + 1 + 8 + 1 + 25 + 1 + strlen(cmd_src) + 20 +
           strlen(uname) + 240 +
           strlen(output_filename); /* 20 is the margin for errors */

  if (p->label)
    maxlen += 3 + strlen(p->label);
  if (p->depend_on_size)
    maxlen += sizeof(dependstr);
  format_dependstr(p, dependstr, sizeof(dependstr), 0);

  time_t t_real;
  time_repr_t r = {0, 's'};
  char buf[128] = " ";
  if (p->state == QUEUED || p->pid == 0) {
    t_real = 0;
  } else {
    time_t t_pause = get_pause_time_by_job(p);
    t_real = get_work_time_by_job(p) + t_pause;
    r = format_time(t_real);
    if (t_real > 0) {
        double p_rate = 100.0 * (double)(t_pause) / t_real;
        if (p_rate < 5) {
            snprintf(buf, sizeof(buf), "%c", r.unit);
        } else {
            snprintf(buf, sizeof(buf), "%c (%.0f%%)", r.unit, p_rate);
        }
    } else {
        snprintf(buf, sizeof(buf), "%c", r.unit);
    }
  }

  line = (char *)malloc(maxlen);
  if (line == NULL)
    error("Malloc for %i failed.\n", maxlen);

  cmd_len = max((int)strlen(cmd_src) + (term_width - maxlen), 20);
  /* Single allocation, single free path: the no-label branch used to shadow
   * this variable and leak the outer allocation on every listed job. */
  cmd = shorten(cmd_src, cmd_len);
  if (p->label) {
    char *label = shorten(p->label, 10); 
    snprintf(line, maxlen, "%-5s %-9s %-6i %-7s %-10s %6.2f%s  %-21s | %s\n",
             jobid_buf, jobstate, p->num_slots, uname, label, r.value, buf, cmd,
             output_filename);
    free(label);
  } else {
    snprintf(line, maxlen, "%-5s %-9s %-6i %-7s %-10s %6.2f%s  %-21s | %s\n",
             jobid_buf, jobstate, p->num_slots, uname, "(..)", r.value, buf, cmd,
             output_filename);
  }
  free(cmd);
  return line;
}

static char *print_result(const struct Job *p) {
  const char *jobstate;
  int maxlen;
  char *line;
  char *cmd;
  const char *output_filename;
  /* 20 chars should suffice for a string like "[int,int,..]&& " */
  char dependstr[1024] = "[]&&";
  time_t real_sec = p->result.real_sec;
  if (real_sec == 0.0) {
    real_sec = p->info.end_time - p->info.start_time; // TODO
  }

  time_repr_t r = format_time(real_sec);
  int cmd_len;
  char jobid_buf[24];

  jobstate = jstate2string_result(p);
  format_job_id(p, jobid_buf, sizeof(jobid_buf));
  output_filename = ofilename_shown(p);

  char *uname = (p->user != NULL)
                    ? p->user->name : "???";
  const char *cmd_src = job_command_shown(p);
  maxlen = 4 + 1 + 10 + 1 + 20 + 1 + 8 + 1 + 25 + 1 + strlen(cmd_src) + 20 +
           strlen(uname) + 240 +
           strlen(output_filename); /* 20 is the margin for errors */

  if (p->label)
    maxlen += 3 + strlen(p->label);
  if (p->depend_on_size)
    maxlen += sizeof(dependstr);
  format_dependstr(p, dependstr, sizeof(dependstr), 1);

  line = (char *)malloc(maxlen);
  if (line == NULL)
    error("Malloc for %i failed.\n", maxlen);

  cmd_len = max((int)strlen(cmd_src) + (term_width - maxlen), 20);
  /* Single allocation, single free path (see print_noresult). */
  cmd = shorten(cmd_src, cmd_len);
  if (p->label) {
    char *label = shorten(p->label, 10);
    snprintf(line, maxlen, "%-5s %-9s %-6i %-7s %-10s %6.2f%c  %-21s | %s\n",
             jobid_buf, jobstate, p->num_slots, uname, label, r.value, r.unit,
             cmd, output_filename);
    free(label);
  } else {
    snprintf(line, maxlen, "%-5s %-9s %-6i %-7s %-10s %6.2f%c  %-21s | %s\n",
             jobid_buf, jobstate, p->num_slots, uname, "(..)", r.value, r.unit,
             cmd, output_filename);
  }
  free(cmd);

  return line;
}

static char *plainprint_noresult(const struct Job *p) {
  const char *jobstate;
  const char *output_filename;
  int maxlen;
  char *line;
  /* 20 chars should suffice for a string like "[int,int,..]&& " */
  char dependstr[256] = "[]&&";
  char jobid_buf[24];

  jobstate = jstate2string(p->state);
  if (p->schedule_time > 0 && p->state == QUEUED)
      jobstate = "Wait   ";
  format_job_id(p, jobid_buf, sizeof(jobid_buf));
  output_filename = ofilename_shown(p);
  char *uname = (p->user != NULL)
                    ? p->user->name : "???";
  const char *cmd = job_command_shown(p);
  maxlen = 4 + 1 + 10 + 1 + 20 + 1 + 8 + 1 + 25 + 1 + strlen(cmd) + 20 +
           strlen(uname) + 2; /* 20 is the margin for errors */

  char* label = "(..)";
  if (p->label) {
    label = p->label;
  }
  maxlen += 3 + strlen(label);

  if (p->depend_on_size)
    maxlen += sizeof(dependstr);
  format_dependstr(p, dependstr, sizeof(dependstr), 1);

  line = (char *)malloc(maxlen);
  if (line == NULL)
    error("Malloc for %i failed.\n", maxlen);
  
  time_t t_pause = get_pause_time_by_job(p);
  time_t t_real = get_work_time_by_job(p) + t_pause;
  time_repr_t r = format_time(t_real);
  char buf[128] = "";
  if (t_real > 0) {
      double p_rate = 100.0 * (double)(t_pause) / t_real;
      if (p_rate < 5) {
          snprintf(buf, sizeof(buf), "%c", r.unit);
      } else {
    snprintf(buf, sizeof(buf), "%c (%.0f%%)", r.unit, p_rate);
      }
  }
  // printf("get runtime %.3f sec for %d\n", runtime, p->pid);
    /*
    if (rate < 80 && is_timeout == 0) {
      sprintf(buf, "%s %d%%", unit, rate);
    } else {
      sprintf(buf, "%s", unit);
    }
    */
  
  snprintf(line, maxlen, "%s\t%s\t%d\t%s\t%s\t%i\t%.2f%s\t%s\t%s\t%s\n",
    jobid_buf, jobstate, p->num_slots, uname, label,
    p->result.errorlevel, r.value, buf, cmd,
    dependstr, output_filename);

  return line;
}


static char *plainprint_result(const struct Job *p) {
  const char *jobstate;
  int maxlen;
  char *line;
  const char *output_filename;
  /* 20 chars should suffice for a string like "[int,int,..]&& " */
  char dependstr[256] = "[]";
  time_t real_sec = p->result.real_sec;

  if (real_sec == 0.0) {
    real_sec = p->info.end_time - p->info.start_time; // TODO
  }
  time_repr_t r = format_time(real_sec);
  char jobid_buf[24];

  jobstate = jstate2string_result(p);
  format_job_id(p, jobid_buf, sizeof(jobid_buf));
  output_filename = ofilename_shown(p);

  char *uname = (p->user != NULL) ? p->user->name : "???";
  const char *cmd = job_command_shown(p);

  maxlen = 4 + 1 + 10 + 1 + 20 + 1 + 8 + 1 + 25 + 1 + strlen(cmd) +
           30 + strlen(uname); /* 30 is the margin for errors */

  
  char* label = "(..)";
  if (p->label) {
    label = p->label;
  }
  maxlen += 3 + strlen(label);

  if (p->depend_on_size)
    maxlen += sizeof(dependstr);
  format_dependstr(p, dependstr, sizeof(dependstr), 0);

  line = (char *)malloc(maxlen);
  if (line == NULL)
    error("Malloc for %i failed.\n", maxlen);

  snprintf(line, maxlen, "%s\t%s\t%d\t%s\t%s\t%i\t%.2f%c\t%s\t%s\t%s\n",
    jobid_buf, jobstate, p->num_slots, uname, label,
    p->result.errorlevel, r.value, r.unit, cmd,
    dependstr, output_filename);
  return line;
}

char *joblist_line(const struct Job *p) {
  char *line;

  if (p->state == FINISHED)
    line = print_result(p);
  else
    line = print_noresult(p);

  return line;
}

char *joblist_line_plain(const struct Job *p) {
  char *line;

  if (p->state == FINISHED)
    line = plainprint_result(p);
  else
    line = plainprint_noresult(p);

  return line;
}

char *joblistdump_torun(const struct Job *p) {
  int maxlen;
  char *line;
  const char *cmd_src = job_command_shown(p);

  maxlen = 10 + strlen(cmd_src) + 20; /* 20 is the margin for errors */

  line = (char *)malloc(maxlen);
  if (line == NULL)
    error("Malloc for %i failed.\n", maxlen);

  snprintf(line, maxlen, "%s\n", cmd_src);

  return line;
}
