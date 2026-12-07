/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Server-side environment and logdir functions.
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main.h"
#include "server_env.h"
#include "jobs.h"
#include "error.h"

/* Variables set with --setenv. They are applied to the server process (so
 * --getenv sees them) *and* remembered by name so they can be shipped to the
 * client that will run the job: the job's environment is the client's
 * environment (run_child() execs there), the server never forks the command
 * itself. Keeping the list here is what makes --setenv reach the job. */
static char **job_env_names = NULL;
static int job_env_count = 0;

void s_get_logdir(int s) {
  send_list_line(s, logdir);
}

void s_set_logdir(const char *path) {
  char *newdir = realloc(logdir, strlen(path) + 1);
  if (newdir == NULL) return;
  logdir = newdir;
  strcpy(logdir, path);
}

static int env_name_index(const char *name) {
  int i;
  for (i = 0; i < job_env_count; i++) {
    if (strcmp(job_env_names[i], name) == 0)
      return i;
  }
  return -1;
}

static void remember_job_env_name(const char *name) {
  char **tmp;
  char *dup;

  if (name == NULL || name[0] == '\0' || env_name_index(name) >= 0)
    return;

  tmp = realloc(job_env_names, (size_t)(job_env_count + 1) * sizeof(char *));
  if (tmp == NULL) {
    warning("Cannot remember --setenv variable '%s'", name);
    return;
  }
  job_env_names = tmp;

  dup = strdup(name);
  if (dup == NULL) {
    warning("Cannot remember --setenv variable '%s'", name);
    return;
  }
  job_env_names[job_env_count++] = dup;
}

static void forget_job_env_name(const char *name) {
  int idx = env_name_index(name);
  if (idx < 0)
    return;
  free(job_env_names[idx]);
  job_env_names[idx] = job_env_names[job_env_count - 1];
  job_env_count--;
  if (job_env_count == 0) {
    free(job_env_names);
    job_env_names = NULL;
  }
}

void s_get_env(int s, int size) {
  char *var = malloc(size > 0 ? (size_t)size : 1);
  int res;
  if (var == NULL || size <= 0) {
    warning("Invalid environment variable name buffer");
    free(var);
    return;
  }
  res = recv_bytes(s, var, size);
  if (res != size) {
    warning("Receiving environment variable name (%i/%i)", res, size);
    free(var);
    return;
  }

  char *val = getenv(var);
  struct Msg m = default_msg();
  m.type = LIST_LINE;
  m.u.size = val ? strlen(val) + 1 : 0;
  send_msg(s, &m);
  if (val)
    send_bytes(s, val, m.u.size);

  free(var);
}

void s_set_env(int s, int size) {
  char *var = malloc(size > 0 ? (size_t)size : 1);
  int res;
  if (var == NULL || size <= 0) {
    warning("Invalid environment variable buffer");
    free(var);
    return;
  }
  res = recv_bytes(s, var, size);
  if (res != size) {
    warning("Receiving environment variable name (%i/%i)", res, size);
    free(var);
    return;
  }

  char *name = strtok(var, "=");
  char *val = strtok(NULL, "=");
  if (name != NULL) {
    setenv(name, val != NULL ? val : "", 1);
    remember_job_env_name(name);
  }
  free(var);
}

void s_unset_env(int s, int size) {
  char *var = malloc(size > 0 ? (size_t)size : 1);
  int res;
  if (var == NULL || size <= 0) {
    warning("Invalid environment variable name buffer");
    free(var);
    return;
  }
  res = recv_bytes(s, var, size);
  if (res != size) {
    warning("Receiving environment variable name (%i/%i)", res, size);
    free(var);
    return;
  }

  unsetenv(var);
  forget_job_env_name(var);
  free(var);
}

/* Serialize every --setenv variable as "NAME=VALUE\n" for the client that is
 * about to run the job. Returns a malloc'd buffer and stores its length in
 * *len (0 when nothing was set). The caller frees it. */
char *s_format_job_env(int *len) {
  size_t total = 1;
  char *buf;
  size_t pos = 0;
  int i;

  *len = 0;
  if (job_env_count == 0)
    return NULL;

  for (i = 0; i < job_env_count; i++) {
    const char *val = getenv(job_env_names[i]);
    total += strlen(job_env_names[i]) + 1 + (val ? strlen(val) : 0) + 1;
  }

  buf = (char *)malloc(total);
  if (buf == NULL) {
    warning("Cannot allocate the --setenv job environment buffer");
    return NULL;
  }

  for (i = 0; i < job_env_count; i++) {
    const char *val = getenv(job_env_names[i]);
    int n = snprintf(buf + pos, total - pos, "%s=%s\n",
                     job_env_names[i], val ? val : "");
    if (n < 0 || (size_t)n >= total - pos)
      break;
    pos += (size_t)n;
  }
  buf[pos] = '\0';
  *len = (int)pos + 1;
  return buf;
}
