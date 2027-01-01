/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    NVIDIA vendor backend for the GPU layer. Uses only the nvidia-smi and
    nvidia-cuda-mps-control command line tools so no NVML/CUDA headers or
    extra libraries are required.
*/
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "error.h"
#include "gpu.h"
#include "gpu_internal.h"

#ifdef LT_GPU

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static int find_in_path(const char *name, char *out, size_t outsz) {
  const char *path = getenv("PATH");
  const char *p;

  if (path == NULL || name == NULL || out == NULL || outsz == 0)
    return 0;
  p = path;
  while (*p != '\0') {
    const char *colon = strchr(p, ':');
    size_t dlen = colon != NULL ? (size_t)(colon - p) : strlen(p);
    if (dlen > 0 && dlen + strlen(name) + 2 < outsz) {
      memcpy(out, p, dlen);
      out[dlen] = '/';
      strcpy(out + dlen + 1, name);
      if (access(out, X_OK) == 0) {
        struct stat st;
        if (stat(out, &st) == 0 && S_ISREG(st.st_mode))
          return 1;
      }
    }
    if (colon == NULL)
      break;
    p = colon + 1;
  }
  return 0;
}

static int find_tool(const char *name, const char *const *fallbacks,
                     char *out, size_t outsz) {
  int i;

  if (find_in_path(name, out, outsz))
    return 1;
  if (fallbacks != NULL) {
    for (i = 0; fallbacks[i] != NULL; i++) {
      struct stat st;
      if (access(fallbacks[i], X_OK) == 0 &&
          stat(fallbacks[i], &st) == 0 && S_ISREG(st.st_mode)) {
        snprintf(out, outsz, "%s", fallbacks[i]);
        return 1;
      }
    }
  }
  out[0] = '\0';
  return 0;
}

static int find_nvidia_smi(char *out, size_t outsz) {
  static const char *const fallbacks[] = {
      "/usr/lib/wsl/lib/nvidia-smi",
      "/usr/bin/nvidia-smi",
      NULL,
  };
  return find_tool("nvidia-smi", fallbacks, out, outsz);
}

static int find_mps_control(char *out, size_t outsz) {
  static const char *const fallbacks[] = {
      "/usr/bin/nvidia-cuda-mps-control",
      "/usr/local/cuda/bin/nvidia-cuda-mps-control",
      "/usr/local/nvidia/bin/nvidia-cuda-mps-control",
      NULL,
  };
  return find_tool("nvidia-cuda-mps-control", fallbacks, out, outsz);
}

static long long now_ms(void) {
  struct timespec ts;

  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

static void write_all_nosigpipe(int fd, const char *data, size_t len) {
  struct sigaction sa, old;
  size_t off = 0;

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_IGN;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGPIPE, &sa, &old);
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    off += (size_t)w;
  }
  sigaction(SIGPIPE, &old, NULL);
}

/* Run a command with a timeout. capture=1 captures stdout into a malloc'd
 * NUL-terminated buffer. Returns 0 when the child exited, -1 on spawn/wait
 * failure, -2 when it timed out and was killed. *exit_code receives the exit
 * status (or -1 for signal/timeout). The child closes inherited descriptors
 * above stderr, so daemonising tools cannot keep server sockets open.
 *
 * The hub installs SIG_CHLD = SIG_IGN, which makes the direct parent's
 * waitpid() useless (ECHILD as soon as the child exits). A small worker
 * process therefore resets SIGCHLD in itself, runs the command, and reports
 * its exit status over a status pipe; the parent never depends on waitpid for
 * the command's status. */
static int run_command(const char *path, char *const argv[],
                       const char *const *env_names,
                       const char *const *env_vals, int nenv,
                       const char *input, int capture, int timeout_ms,
                       char **out_buf, size_t *out_len, int *exit_code) {
  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int st_pipe[2] = {-1, -1};
  pid_t worker;
  char *buf = NULL;
  size_t buflen = 0;
  size_t bufcap = 4096;
  int status_code = -1;
  char st_buf[sizeof(int)];
  size_t st_have = 0;
  int st_done = 0;
  int timed_out = 0;
  int eof = 0;
  long long start;

  if (out_buf != NULL)
    *out_buf = NULL;
  if (out_len != NULL)
    *out_len = 0;
  if (exit_code != NULL)
    *exit_code = -1;
  if (capture) {
    buf = (char *)malloc(bufcap);
    if (buf == NULL)
      return -1;
    buf[0] = '\0';
  }
  if (input != NULL && pipe(in_pipe) != 0) {
    free(buf);
    return -1;
  }
  if (capture && pipe(out_pipe) != 0) {
    if (input != NULL) {
      close(in_pipe[0]);
      close(in_pipe[1]);
    }
    free(buf);
    return -1;
  }
  if (pipe(st_pipe) != 0) {
    if (input != NULL) {
      close(in_pipe[0]);
      close(in_pipe[1]);
    }
    if (capture) {
      close(out_pipe[0]);
      close(out_pipe[1]);
    }
    free(buf);
    return -1;
  }

  worker = fork();
  if (worker < 0) {
    if (input != NULL) {
      close(in_pipe[0]);
      close(in_pipe[1]);
    }
    if (capture) {
      close(out_pipe[0]);
      close(out_pipe[1]);
    }
    close(st_pipe[0]);
    close(st_pipe[1]);
    free(buf);
    return -1;
  }
  if (worker == 0) {
    /* Worker: own process group so the parent can kill the whole command,
     * and reset SIGCHLD so it can reap the command itself. */
    pid_t cmd;
    int status;
    pid_t w;
    int code;

    setpgid(0, 0);
    signal(SIGCHLD, SIG_DFL);
    close(st_pipe[0]);
    if (input != NULL)
      close(in_pipe[1]);
    if (capture)
      close(out_pipe[0]);

    cmd = fork();
    if (cmd < 0) {
      code = -1;
      if (write(st_pipe[1], &code, sizeof(code)) < 0) {
        /* nothing more we can do */
      }
      close(st_pipe[1]);
      _exit(1);
    }
    if (cmd == 0) {
      int fd;
      int i;
      long maxfd;

      if (input != NULL) {
        dup2(in_pipe[0], STDIN_FILENO);
      } else {
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0) {
          dup2(fd, STDIN_FILENO);
          if (fd > 2)
            close(fd);
        }
      }
      if (capture) {
        dup2(out_pipe[1], STDOUT_FILENO);
      } else {
        fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) {
          dup2(fd, STDOUT_FILENO);
          if (fd > 2)
            close(fd);
        }
      }
      fd = open("/dev/null", O_WRONLY);
      if (fd >= 0) {
        dup2(fd, STDERR_FILENO);
        if (fd > 2)
          close(fd);
      }
      close(st_pipe[1]);
      maxfd = sysconf(_SC_OPEN_MAX);
      if (maxfd < 4 || maxfd > 4096)
        maxfd = 1024;
      for (fd = 3; fd < (int)maxfd; fd++)
        close(fd);
      for (i = 0; i < nenv; i++)
        setenv(env_names[i], env_vals[i], 1);
      execv(path, argv);
      _exit(127);
    }

    /* Worker parent of cmd. */
    if (input != NULL)
      close(in_pipe[0]);
    if (capture)
      close(out_pipe[1]);
    do {
      w = waitpid(cmd, &status, 0);
    } while (w < 0 && errno == EINTR);
    if (w == cmd && WIFEXITED(status))
      code = WEXITSTATUS(status);
    else
      code = -1;
    if (write(st_pipe[1], &code, sizeof(code)) < 0) {
      /* nothing more we can do */
    }
    close(st_pipe[1]);
    _exit(0);
  }

  /* Parent. */
  if (input != NULL) {
    close(in_pipe[0]);
    write_all_nosigpipe(in_pipe[1], input, strlen(input));
    close(in_pipe[1]);
  }
  if (capture) {
    int flags;
    close(out_pipe[1]);
    flags = fcntl(out_pipe[0], F_GETFL, 0);
    if (flags >= 0)
      fcntl(out_pipe[0], F_SETFL, flags | O_NONBLOCK);
  }
  close(st_pipe[1]);
  {
    int flags = fcntl(st_pipe[0], F_GETFL, 0);
    if (flags >= 0)
      fcntl(st_pipe[0], F_SETFL, flags | O_NONBLOCK);
  }
  if (!capture)
    eof = 1;

  start = now_ms();
  for (;;) {
    struct pollfd pfds[2];
    int nfds = 0;
    int out_slot = -1;
    int st_slot = -1;
    int pr;

    if (capture && !eof) {
      out_slot = nfds;
      pfds[nfds].fd = out_pipe[0];
      pfds[nfds].events = POLLIN;
      pfds[nfds].revents = 0;
      nfds++;
    }
    if (!st_done) {
      st_slot = nfds;
      pfds[nfds].fd = st_pipe[0];
      pfds[nfds].events = POLLIN;
      pfds[nfds].revents = 0;
      nfds++;
    }
    if (nfds == 0)
      break;
    pr = poll(pfds, (nfds_t)nfds, 20);
    if (pr > 0) {
      if (out_slot >= 0 &&
          (pfds[out_slot].revents & (POLLIN | POLLHUP | POLLERR))) {
        for (;;) {
          char tmp[4096];
          ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
          if (n > 0) {
            if (buflen + (size_t)n + 1 > bufcap) {
              size_t ncap = bufcap * 2;
              char *nbuf;
              while (ncap < buflen + (size_t)n + 1)
                ncap *= 2;
              nbuf = (char *)realloc(buf, ncap);
              if (nbuf != NULL) {
                buf = nbuf;
                bufcap = ncap;
              }
            }
            if (buflen + (size_t)n + 1 <= bufcap) {
              memcpy(buf + buflen, tmp, (size_t)n);
              buflen += (size_t)n;
            }
          } else if (n == 0) {
            eof = 1;
            break;
          } else {
            if (errno == EINTR)
              continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
              break;
            eof = 1;
            break;
          }
        }
      }
      if (st_slot >= 0 &&
          (pfds[st_slot].revents & (POLLIN | POLLHUP | POLLERR))) {
        for (;;) {
          ssize_t n;
          if (st_have >= sizeof(st_buf)) {
            st_done = 1;
            break;
          }
          n = read(st_pipe[0], st_buf + st_have, sizeof(st_buf) - st_have);
          if (n > 0) {
            st_have += (size_t)n;
            if (st_have >= sizeof(st_buf)) {
              memcpy(&status_code, st_buf, sizeof(status_code));
              st_done = 1;
              break;
            }
          } else if (n == 0) {
            st_done = 1;
            break;
          } else {
            if (errno == EINTR)
              continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
              break;
            st_done = 1;
            break;
          }
        }
      }
    }
    if (st_done && eof)
      break;
    if (now_ms() - start >= (long long)timeout_ms) {
      timed_out = 1;
      kill(-worker, SIGKILL);
      kill(worker, SIGKILL);
      break;
    }
  }

  /* Reap the worker where we can (ECHILD is normal with SIGCHLD ignored). */
  for (;;) {
    int wst;
    pid_t w = waitpid(worker, &wst, timed_out ? 0 : 0);
    if (w < 0 && errno == EINTR)
      continue;
    break;
  }

  if (capture) {
    close(out_pipe[0]);
    buf[buflen] = '\0';
  }
  close(st_pipe[0]);
  if (exit_code != NULL) {
    if (timed_out)
      *exit_code = -1;
    else
      *exit_code = status_code;
  }
  if (timed_out) {
    free(buf);
    return -2;
  }
  if (capture) {
    if (out_buf != NULL) {
      *out_buf = buf;
      if (out_len != NULL)
        *out_len = buflen;
    } else {
      free(buf);
    }
  }
  return 0;
}

static char *trim_str(char *s) {
  char *e;

  while (*s != '\0' && isspace((unsigned char)*s))
    s++;
  e = s + strlen(s);
  while (e > s && isspace((unsigned char)e[-1]))
    e--;
  *e = '\0';
  return s;
}

static int parse_gpu_line(char *line, struct GpuDevice *dev) {
  char *c1;
  char *rest;
  char *c_bus;
  char *c_uuid;
  char *c_mem;
  char *idx_s;
  char *bus_s;
  char *uuid_s;
  char *mem_s;
  char *name_s;
  char *end;
  long idx;
  double mib;

  c1 = strchr(line, ',');
  if (c1 == NULL)
    return 0;
  *c1 = '\0';
  idx_s = trim_str(line);
  rest = c1 + 1;

  c_bus = strrchr(rest, ',');
  if (c_bus == NULL)
    return 0;
  *c_bus = '\0';
  bus_s = trim_str(c_bus + 1);

  c_uuid = strrchr(rest, ',');
  if (c_uuid == NULL)
    return 0;
  *c_uuid = '\0';
  uuid_s = trim_str(c_uuid + 1);

  c_mem = strrchr(rest, ',');
  if (c_mem == NULL)
    return 0;
  *c_mem = '\0';
  mem_s = trim_str(c_mem + 1);

  name_s = trim_str(rest);
  if (idx_s[0] == '\0' || bus_s[0] == '\0' || mem_s[0] == '\0')
    return 0;
  errno = 0;
  idx = strtol(idx_s, &end, 10);
  if (errno != 0 || end == idx_s || *end != '\0' || idx < 0 ||
      idx >= GPU_MAX_DEVICES)
    return 0;

  errno = 0;
  mib = strtod(mem_s, &end);
  if (end == mem_s || errno == ERANGE || !(mib > 0.0) || mib != mib)
    return 0;
  if (mib > (double)INT64_MAX / (1024.0 * 1024.0))
    return 0;

  memset(dev, 0, sizeof(*dev));
  dev->id = (int)idx;
  dev->present = 1;
  snprintf(dev->type, sizeof(dev->type), "%s", name_s);
  snprintf(dev->uuid, sizeof(dev->uuid), "%s", uuid_s);
  gpu_normalize_busid(bus_s, dev->bus_id, sizeof(dev->bus_id));
  dev->total_mem = (int64_t)(mib * (1024.0 * 1024.0) + 0.5);
  dev->used_mem = 0;
  return dev->total_mem > 0;
}

static int nv_discover(struct GpuDevice *out, int max, int *count) {
  char smi[PATH_MAX];
  char *argv[4];
  char *buf = NULL;
  size_t len = 0;
  int exit_code = 0;
  int rc;
  int n = 0;
  int seen[GPU_MAX_DEVICES] = {0};
  char *p;
  int i;

  *count = 0;
  if (!find_nvidia_smi(smi, sizeof(smi))) {
    warning("GPU: nvidia-smi not found in PATH or fallback paths");
    return -1;
  }
  argv[0] = smi;
  argv[1] = (char *)"--query-gpu=index,name,memory.total,uuid,pci.bus_id";
  argv[2] = (char *)"--format=csv,noheader,nounits";
  argv[3] = NULL;
  rc = run_command(smi, argv, NULL, NULL, 0, NULL, 1, 10000, &buf, &len,
                   &exit_code);
  if (rc != 0 || exit_code != 0) {
    if (rc == -2)
      warning("GPU: nvidia-smi --query-gpu timed out");
    else
      warning("GPU: nvidia-smi --query-gpu failed (status %d)", exit_code);
    free(buf);
    return -1;
  }
  p = buf;
  while (p != NULL && *p != '\0') {
    char *nl = strchr(p, '\n');
    char *line;
    struct GpuDevice dev;

    if (nl != NULL)
      *nl = '\0';
    line = trim_str(p);
    if (*line != '\0' && parse_gpu_line(line, &dev)) {
      if (!seen[dev.id]) {
        if (n < max) {
          out[n++] = dev;
          seen[dev.id] = 1;
        }
      }
    }
    p = nl != NULL ? nl + 1 : NULL;
  }
  free(buf);
  /* Keep discovery in ascending vendor index order. */
  for (i = 1; i < n; i++) {
    struct GpuDevice cur = out[i];
    int j = i - 1;
    while (j >= 0 && out[j].id > cur.id) {
      out[j + 1] = out[j];
      j--;
    }
    out[j + 1] = cur;
  }
  *count = n;
  return 0;
}

/* ---- MPS --------------------------------------------------------------- */

static const char *const MPS_ENV_NAMES[] = {
    "CUDA_MPS_PIPE_DIRECTORY",
    "CUDA_MPS_LOG_DIRECTORY",
};
static const char *const MPS_ENV_VALS[] = {
    GPU_MPS_PIPE_DIR,
    GPU_MPS_LOG_DIR,
};
static int mps_started_by_us = 0;
static int mps_active = 0;

int gpu_mps_is_active(void) { return mps_active; }

static int mkdir_if_needed(const char *path) {
  if (mkdir(path, 0777) == 0) {
    chmod(path, 0777);
    return 0;
  }
  if (errno == EEXIST) {
    chmod(path, 0777);
    return 0;
  }
  return -1;
}

static int mps_server_running(const char *control) {
  char *out = NULL;
  size_t outlen = 0;
  int exit_code = 0;
  int rc;
  int running = 0;
  char *argv[2];
  char *p;

  argv[0] = (char *)control;
  argv[1] = NULL;
  rc = run_command(control, argv, MPS_ENV_NAMES, MPS_ENV_VALS, 2,
                   "get_server_list\n", 1, 5000, &out, &outlen, &exit_code);
  if (rc != 0 || exit_code != 0) {
    free(out);
    return 0;
  }
  p = out;
  while (p != NULL && *p != '\0') {
    char *nl = strchr(p, '\n');
    char *line;
    char *q;
    int digits = 0;

    if (nl != NULL)
      *nl = '\0';
    line = trim_str(p);
    if (*line != '\0') {
      q = line;
      while (*q != '\0' && isdigit((unsigned char)*q)) {
        q++;
        digits = 1;
      }
      if (digits && *q == '\0') {
        running = 1;
        break;
      }
    }
    p = nl != NULL ? nl + 1 : NULL;
  }
  free(out);
  return running;
}

static int nv_mps_ensure(void) {
  char control[PATH_MAX];
  char *argv[3];
  int exit_code = 0;
  int rc;

  if (mkdir_if_needed(GPU_MPS_PIPE_DIR) != 0)
    warning("GPU: cannot create MPS pipe directory %s: %s", GPU_MPS_PIPE_DIR,
            strerror(errno));
  if (mkdir_if_needed(GPU_MPS_LOG_DIR) != 0)
    warning("GPU: cannot create MPS log directory %s: %s", GPU_MPS_LOG_DIR,
            strerror(errno));

  if (!find_mps_control(control, sizeof(control))) {
    warning("GPU: nvidia-cuda-mps-control not found; the shared MPS service "
            "is unavailable (continuing without MPS)");
    mps_active = 0;
    return 0;
  }
  if (mps_server_running(control)) {
    mps_started_by_us = 0;
    mps_active = 1;
    return 0;
  }
  argv[0] = control;
  argv[1] = (char *)"-d";
  argv[2] = NULL;
  rc = run_command(control, argv, MPS_ENV_NAMES, MPS_ENV_VALS, 2, NULL, 0,
                   10000, NULL, NULL, &exit_code);
  if (rc == 0 && exit_code == 0) {
    mps_started_by_us = 1;
    mps_active = 1;
  } else {
    warning("GPU: failed to start shared MPS service with '%s -d' "
            "(status %d); continuing without MPS", control, exit_code);
    mps_started_by_us = 0;
    mps_active = 0;
  }
  return 0;
}

static void nv_mps_shutdown(void) {
  char control[PATH_MAX];
  char *argv[2];
  int exit_code = 0;

  if (!mps_started_by_us)
    return;
  mps_started_by_us = 0;
  mps_active = 0;
  if (!find_mps_control(control, sizeof(control)))
    return;
  argv[0] = control;
  argv[1] = NULL;
  run_command(control, argv, MPS_ENV_NAMES, MPS_ENV_VALS, 2, "quit\n", 0,
              5000, NULL, NULL, &exit_code);
  /* Failures are deliberately ignored: best-effort cleanup on shutdown. */
}

/* ---- compute-app query ------------------------------------------------ */

static int nv_query_apps(struct GpuVendorApp **apps, int *count) {
  char smi[PATH_MAX];
  char *argv[4];
  char *buf = NULL;
  size_t len = 0;
  int exit_code = 0;
  int rc;
  struct GpuVendorApp *list = NULL;
  size_t list_count = 0;
  size_t list_cap = 0;
  char *p;

  *apps = NULL;
  *count = 0;
  if (!find_nvidia_smi(smi, sizeof(smi)))
    return -1;
  argv[0] = smi;
  argv[1] = (char *)"--query-compute-apps=pid,gpu_bus_id,used_memory";
  argv[2] = (char *)"--format=csv,noheader,nounits";
  argv[3] = NULL;
  rc = run_command(smi, argv, NULL, NULL, 0, NULL, 1, 10000, &buf, &len,
                   &exit_code);
  if (rc != 0 || exit_code != 0) {
    free(buf);
    return -1;
  }
  p = buf;
  while (p != NULL && *p != '\0') {
    char *nl = strchr(p, '\n');
    char *line;
    char *c1;
    char *c2;
    char *pid_s;
    char *bus_s;
    char *mem_s;
    char *end;
    long pid_val;
    double mib;
    struct GpuVendorApp app;

    if (nl != NULL)
      *nl = '\0';
    line = trim_str(p);
    p = nl != NULL ? nl + 1 : NULL;
    if (*line == '\0')
      continue;
    c1 = strchr(line, ',');
    if (c1 == NULL)
      continue;
    *c1 = '\0';
    pid_s = trim_str(line);
    c2 = strrchr(c1 + 1, ',');
    if (c2 == NULL)
      continue;
    *c2 = '\0';
    bus_s = trim_str(c1 + 1);
    mem_s = trim_str(c2 + 1);

    errno = 0;
    pid_val = strtol(pid_s, &end, 10);
    if (errno != 0 || end == pid_s || *end != '\0' || pid_val <= 0)
      continue;
    errno = 0;
    mib = strtod(mem_s, &end);
    if (end == mem_s || errno == ERANGE || !(mib > 0.0) || mib != mib)
      continue;
    if (mib > (double)INT64_MAX / (1024.0 * 1024.0))
      continue;

    memset(&app, 0, sizeof(app));
    app.pid = (pid_t)pid_val;
    gpu_normalize_busid(bus_s, app.bus_id, sizeof(app.bus_id));
    if (app.bus_id[0] == '\0')
      continue;
    app.used_mem = (int64_t)(mib * (1024.0 * 1024.0) + 0.5);
    if (app.used_mem < 0)
      continue;

    if (list_count == list_cap) {
      size_t ncap = list_cap == 0 ? 16 : list_cap * 2;
      struct GpuVendorApp *nlst =
          (struct GpuVendorApp *)realloc(list, ncap * sizeof(*list));
      if (nlst == NULL) {
        free(list);
        free(buf);
        return -1;
      }
      list = nlst;
      list_cap = ncap;
    }
    list[list_count++] = app;
  }
  free(buf);
  *apps = list;
  *count = (int)list_count;
  return 0;
}

static void nv_free_apps(struct GpuVendorApp *apps) { free(apps); }

static const struct GpuVendorOps nvidia_ops = {
    .name = "nvidia",
    .discover = nv_discover,
    .mps_ensure = nv_mps_ensure,
    .mps_shutdown = nv_mps_shutdown,
    .query_apps = nv_query_apps,
    .free_apps = nv_free_apps,
};

const struct GpuVendorOps *gpu_nvidia_ops(void) { return &nvidia_ops; }

#endif /* LT_GPU */
