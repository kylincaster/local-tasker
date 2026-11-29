/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <dirent.h>

#include "main.h"
#include "server_start.h"
#include "sockpath.h"
#include "server.h"
#include "error.h"
#include "user.h"
#include "runtime_limit.h"
#include "sqlite.h"
#include "version.h"
#ifdef LT_CPU_BIND
#include "cpu_bind.h"
#endif

static int fork_server();

static void try_check_ownership() {
  int res;
  struct stat socketstat;

  if (!should_check_owner)
    return;

  res = stat(socket_path, &socketstat);

  if (res != 0)
    error("Cannot state the socket %s.", socket_path);

  // if (socketstat.st_uid != getuid())
  //  error("The uid %i does not own the socket %s.", getuid(), socket_path);
}

void wait_server_up(int fd) {
  char a;

  read(fd, &a, 1);
  close(fd);
}

static void server_info() {
  printf("LocalTasker v" LT_MAKE_STR(LT_VERSION) "  (PID %d)\n", getpid());
#ifdef LT_CPU_BIND
  printf("  CPU binding : %s\n", cpu_bind_enabled() ? "ON" : "OFF");
#endif
  printf("  Socket      : %s  [LT_SOCKET]\n", socket_path);
  printf("  Users       : %s  [LT_USER_PATH]\n", get_user_path());
  printf("  Log         : %s  [LT_LOGFILE_PATH]\n", set_server_logfile());
  printf("  DB          : %s  [LT_SQLITE_PATH]\n", get_sqlite_path());
  time_repr_t r = format_time(get_max_wall_time());
  printf("  Max wall    : %.2f %c  [LT_MAX_WALL_TIME]\n", r.value, r.unit);
}

static void server_daemon() {
  server_info();
  server_main(0, socket_path);
  exit(EXIT_SUCCESS);
}

/* Returns the fd where to wait for the parent notification */
static int fork_server() {
  int pid;
  int p[2];

  /* !!! stdin/stdout */
  pipe(p);

  pid = fork();
  switch (pid) {
  case 0: /* Child */
    close(p[0]);
    close(server_socket);
    /* Close all std handles for the server */
    close(0);
    close(1);
    close(2);
    setsid();
    server_info();
    server_main(p[1], socket_path);
    exit(EXIT_SUCCESS);
    break;
  case -1: /* Error */
    return -1;
  default: /* Parent */
    server_info();
    close(p[1]);
  }
  /* Return the read fd */
  return p[0];
}

void notify_parent(int fd) {
  char a = 'a';
  write(fd, &a, 1);
  close(fd);
}

/* Check no other instance of this binary is running as root.
   Returns 0 if single, -1 if another instance found. */
static int ensure_single_instance(void) {
  char my_exe[512];
  ssize_t len;

  len = readlink("/proc/self/exe", my_exe, sizeof(my_exe) - 1);
  if (len <= 0) return 0; /* can't check, allow */
  my_exe[len] = '\0';

  DIR *dir = opendir("/proc");
  if (dir == NULL) return 0; /* can't check, allow */

  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    pid_t pid = (pid_t)atoi(ent->d_name);
    if (pid == getpid()) continue;

    char path_buf[512], link_buf[512];
    snprintf(path_buf, sizeof(path_buf), "/proc/%d/exe", pid);
    len = readlink(path_buf, link_buf, sizeof(link_buf) - 1);
    if (len <= 0) continue;
    link_buf[len] = '\0';

    if (strcmp(my_exe, link_buf) == 0) {
      /* Check it's actually running as root */
      char stat_path[256];
      snprintf(stat_path, sizeof(stat_path), "/proc/%d/status", pid);
      FILE *fp = fopen(stat_path, "r");
      if (fp) {
        char line[256];
        int is_root = 0;
        while (fgets(line, sizeof(line), fp)) {
          if (strncmp(line, "Uid:", 4) == 0) {
            int real_uid;
            sscanf(line, "Uid:\t%d", &real_uid);
            if (real_uid == 0) is_root = 1;
            break;
          }
        }
        fclose(fp);
        if (is_root) {
          printf("Error: another instance of localtasker server is already running (PID %d)\n", pid);
          closedir(dir);
          return -1;
        }
      }
    }
  }
  closedir(dir);
  return 0;
}

static time_t get_process_uptime(pid_t pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/stat", pid);
  FILE *fp = fopen(path, "r");
  if (!fp) return -1;

  char buf[1024];
  if (!fgets(buf, sizeof(buf), fp)) {
    fclose(fp);
    return -1;
  }
  fclose(fp);

  /* Find closing ')' of the comm field (field 2) */
  char *ptr = strrchr(buf, ')');
  if (!ptr) return -1;
  ptr += 2; /* Skip ") " to reach field 3 (state) */

  /* Skip fields 3-21 (19 fields) to reach starttime (field 22) */
  int i;
  for (i = 0; i < 19; i++) {
    ptr = strchr(ptr, ' ');
    if (!ptr) return -1;
    ptr++;
  }

  /* Read starttime (clock ticks since boot) */
  unsigned long long starttime;
  if (sscanf(ptr, "%llu", &starttime) != 1) return -1;

  /* Read system uptime from /proc/uptime */
  FILE *ufp = fopen("/proc/uptime", "r");
  if (!ufp) return -1;
  double uptime_secs;
  if (fscanf(ufp, "%lf", &uptime_secs) != 1) {
    fclose(ufp);
    return -1;
  }
  fclose(ufp);

  long ticks_per_sec = sysconf(_SC_CLK_TCK);
  if (ticks_per_sec <= 0) return -1;

  double process_start_secs = (double)starttime / ticks_per_sec;
  double process_uptime = uptime_secs - process_start_secs;
  if (process_uptime < 0) return 0; /* safety clamp */

  return (time_t)process_uptime;
}

int ensure_single_instance_kill(int grace_seconds) {
  char my_exe[512];
  ssize_t len;
  int killed = 0;

  len = readlink("/proc/self/exe", my_exe, sizeof(my_exe) - 1);
  if (len <= 0) return 0;
  my_exe[len] = '\0';

  DIR *dir = opendir("/proc");
  if (!dir) return 0;

  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    pid_t pid = (pid_t)atoi(ent->d_name);
    if (pid == getpid()) continue;

    char path_buf[512], link_buf[512];
    snprintf(path_buf, sizeof(path_buf), "/proc/%d/exe", pid);
    len = readlink(path_buf, link_buf, sizeof(link_buf) - 1);
    if (len <= 0) continue;
    link_buf[len] = '\0';

    if (strcmp(my_exe, link_buf) != 0) continue;

    /* Check if process runs as root */
    snprintf(path_buf, sizeof(path_buf), "/proc/%d/status", pid);
    FILE *fp = fopen(path_buf, "r");
    if (!fp) continue;
    char line[256];
    int is_root = 0;
    while (fgets(line, sizeof(line), fp)) {
      if (strncmp(line, "Uid:", 4) == 0) {
        int real_uid;
        sscanf(line, "Uid:\t%d", &real_uid);
        if (real_uid == 0) is_root = 1;
        break;
      }
    }
    fclose(fp);
    if (!is_root) continue;

    /* Check uptime and kill if older than grace period */
    time_t uptime = get_process_uptime(pid);
    if (uptime < 0) continue; /* skip if can't determine */
    if (uptime > grace_seconds) {
      printf("only-daemon: killing old root instance PID %d (uptime %lds)\n",
             (int)pid, (long)uptime);
      kill(-pid, SIGKILL);
      killed++;
    }
  }
  closedir(dir);
  return killed;
}

int ensure_server_up(int daemonFlag) {
  int res;
  int notify_fd = -1;
  server_socket = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_socket == -1)
    error("getting the server socket");

  create_socket_path(&socket_path);
  if (daemonFlag == 1)
    remove(socket_path); // try to delete it
  res = try_connect(server_socket);

  /* Good connection */
  if (res == 0) {
    try_check_ownership();
    free(socket_path);
    return 1;
  }

  /* If error other than "No one listens on the other end"... */
  if (!(errno == ENOENT || errno == ECONNREFUSED))
    error("Error: cannot connect to the server");

  if (errno == ECONNREFUSED)
    unlink(socket_path);

  int optval = 1;
  if (setsockopt(server_socket, SOL_SOCKET, SO_PASSCRED, &optval,
                 sizeof(optval)) == -1)
    error("Error: cannot setup SO_PASSCRED");

  /* Try starting the server */
  if (getuid() == root_UID) {
    if (!command_line.start_service && !daemonFlag) {
      error("Server not running. Start it with 'localtasker --start-service'.");
    }
    if (daemonFlag) {
      if (command_line.only_daemon) {
        printf("Start localtasker server in only-daemon mode\n");
        ensure_single_instance_kill(5);
      } else {
        if (ensure_single_instance() != 0) {
          error("Error: another localtasker server instance is already running.");
        }
        printf("Start localtasker server as daemon\n");
      }
      server_daemon();
    } else {
      printf("start localtasker server\n");
      notify_fd = fork_server();
    }
  } else {
    printf("Running the LocalTasker server as the ROOT user is the only "
           "allowed option.\n");
  }

  if (notify_fd != -1) {
    wait_server_up(notify_fd);
  }
  res = try_connect(server_socket);

  
  free(socket_path);
  /* The second time didn't work. Abort. */
  if (res == -1) {
    error("Error: Failed to start the server.\n");
  }
  /* Good connection on the second time */
  return 1;
}
