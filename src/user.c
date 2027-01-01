
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "defaults.h"
#include "config.h"
#include "error.h"
#include "main.h"
#include "user.h"
#include <pwd.h>

void send_list_line(int s, const char *str);
void error(const char *str, ...);

vec_t users_vec;
int server_uid;
char *logfile_path;

//按空格自动分割子串的函数
const char *set_server_logfile() {
  logfile_path = strdup(config_resolve_path(config_global()->logfile_path));
  return logfile_path;
}

/*
  uid from user_number is 1-indexing
  The minimal uid for a valid user is 1;
*/
void write_logfile(const struct Job *p) {
  // char buf[1024] = "";
  FILE *f = fopen(logfile_path, "a");
  if (f == NULL) {
    warning("Cannot open job log file '%s'", logfile_path);
    return;
  }
  static char buf[100];
  time_t now = time(0);
  strftime(buf, 100, "%Y-%m-%d %H:%M:%S", localtime(&now));
  // snprintf(buf, 1024, "[%d] %s @ %s\n", p->jobid, p->command, date);
  char *label = "..";
  if (p->label)
    label = p->label;
  fprintf(f, "[%d] %s P:%d <%s> Pid: %d CMD: %s @ %s\n", p->jobid,
          p->user->name, p->num_slots, label, p->pid, p->command, buf);
  fclose(f);
}

/*
static int find_user_by_name(const char *name) {
  for (int i = 0; i < user_number; i++) {
    if (strcmp(user_name[i], name) == 0)
      return i;
  }
  return -1;
}
*/

int read_first_jobid_from_logfile(const char *path) {
  FILE *fp;
  fp = fopen(path, "r");
  if (fp == NULL)
    return 1000; // default start from 1000
  char *line = NULL;
  size_t len = 0;
  size_t read;
  int jobid;

  while ((read = getline(&line, &len, fp)) != -1) {
  }
  fclose(fp);

  if (line == NULL) {
    free(line);
    return 999 + 1;
  }

  int res = sscanf(line, "[%d]", &jobid);
  if (res != 1 || jobid <= 0) {
    jobid = 999;
  }

  printf("last line is %s with jobid = %d\n", line, jobid);
  free(line);
  return jobid + 1;
}

void read_user_file(const char *path) {
  server_uid = getuid();
  (void)path; /* configuration now comes from config.ini, not user.txt */

  /* Build the user table from config.ini:
   *   - every explicitly configured [user:NAME] becomes an entry
   *   - [user:root] provides the limits for uid 0
   * Users not listed in config.ini are rejected at accept time.
   * The vec already holds the root entry created by server_main(). */
  const struct UserLimit *rl = config_root_limit();
  struct User *rooth = find_user_by_uid(0);
  if (rooth != NULL) {
    rooth->max_slots = rl->slots;
    rooth->max_wall_time = rl->max_wall_time;
    snprintf(rooth->credential, sizeof(rooth->credential), "%s",
             rl->credential);
#ifdef LT_GPU
    rooth->gpu_memory[0] = '\0';
    rooth->has_gpu_memory = rl->has_gpu_memory;
    if (rl->has_gpu_memory)
      snprintf(rooth->gpu_memory, sizeof(rooth->gpu_memory), "%s",
               rl->gpu_memory);
#endif
    work_tree_user_defaults(rooth);
  }

  for (int i = 0; i < config_user_limit_count(); i++) {
    const struct UserLimit *lim = config_user_limit_at(i);
    struct passwd *pw;

    if (strcmp(lim->name, "root") == 0) continue;

    pw = getpwnam(lim->name);
    if (pw == NULL) {
      printf("Warning: user '%s' from config not found on system, skipping\n",
             lim->name);
      continue;
    }
    if ((int)vec_size(&users_vec) >= USER_MAX) {
      printf("Warning: user table full, skipping '%s'\n", lim->name);
      continue;
    }

    struct User *u = find_user_by_uid((uid_t)pw->pw_uid);
    if (u == NULL) {
      u = (struct User *)calloc(1, sizeof(struct User));
      if (u == NULL) continue;
      u->uid = (uid_t)pw->pw_uid;
      snprintf(u->name, USER_NAME_WIDTH, "%s", lim->name);
      vec_push(&users_vec, u);
    }
    u->max_slots = lim->slots;
    u->max_wall_time = lim->max_wall_time;
    snprintf(u->credential, sizeof(u->credential), "%s", lim->credential);
#ifdef LT_GPU
    u->gpu_memory[0] = '\0';
    u->has_gpu_memory = lim->has_gpu_memory;
    if (lim->has_gpu_memory)
      snprintf(u->gpu_memory, sizeof(u->gpu_memory), "%s",
               lim->gpu_memory);
#endif
    work_tree_user_defaults(u);
  }
}

const char *uid2user_name(int uid) {
  struct User *u = find_user_by_uid((uid_t)uid);
  if (u != NULL) {
    return u->name;
  } else {
    return "Unknown";
  }
}

struct User *find_user_by_uid(uid_t uid) {
  size_t n = vec_size(&users_vec);
  for (size_t i = 0; i < n; i++) {
    struct User *u = (struct User *)vec_get(&users_vec, i);
    if (uid == u->uid) {
      return u;
    }
  }
  return NULL;
}

struct User *get_user_by_pid(pid_t pid) {
  if (pid <= 0) return NULL;
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/status", pid);
  FILE *fp = fopen(path, "r");
  if (!fp) return NULL;

  uid_t uid = (uid_t)-1;
  char line[256];
  while (fgets(line, sizeof(line), fp)) {
    if (strncmp(line, "Uid:", 4) == 0) {
      int real_uid;
      sscanf(line, "Uid:\t%d", &real_uid);
      uid = (uid_t)real_uid;
      break;
    }
  }
  fclose(fp);

  if (uid == (uid_t)-1) return NULL;
  return find_user_by_uid(uid);
}

void kill_pids(int parent_pid, int signal, const char* cmd) {
  char path[256];
  DIR *dir;
  struct dirent *entry;

  snprintf(path, sizeof(path), "/proc/%d/task", parent_pid);

  if ((dir = opendir(path)) == NULL) {
    // printf("Cannot find PID from %s\n", path);
    return;
  }

  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
      continue;
    }

    int tid = atoi(entry->d_name);
    // printf("TID: %d\n", tid);
    snprintf(path, sizeof(path), "/proc/%d/task/%d/children", parent_pid, tid);

    FILE *file = fopen(path, "r");
    if (file == NULL) {
      printf("cannot open %s\n", path);
      continue;
    }
    int cPID;
    while (fscanf(file, "%d", &cPID) == 1) {
      // printf("Children PID: %d\n", cPID);
      kill_pids(cPID, signal, cmd);
    }
    fclose(file);
  }
  closedir(dir);

  if (signal >= 0 && kill(parent_pid, signal) != 0) {
    printf("kill %d -%d ", parent_pid, signal);
    perror("Error resuming process");
  }

  if (cmd != NULL) {
    char buf[1024] = "";
    snprintf(buf, 1024, "%s %d", cmd, parent_pid);
    printf("%s\n", buf);
    int result = system(buf);

    if (result == -1) {
      ; // perror("Error executing command");
    }
  }
}
