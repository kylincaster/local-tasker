/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>

#ifdef linux
#include <sys/time.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>

#ifdef HAVE_UCRED_H
#include <ucred.h>
#endif
#ifdef HAVE_SYS_UCRED_H
#include <sys/ucred.h>
#endif

#include <unistd.h>
#include <pwd.h>

#include "main.h"
#include "user.h"
#include "vec.h"

#include "defaults.h"
#include "config.h"
#include "server.h"
#include "jobs.h"
#include "error.h"
#include "notify.h"
#include "job_ops.h"
#include "server_user.h"
#include "server_env.h"
#include "server_start.h"
#include "sqlite.h"
#include "cgroups.h"
#include "resource.h"
#ifdef LT_CPU_BIND
#include "cpu_bind.h"
#endif
#ifdef LT_GPU
#include "gpu.h"
#endif
#ifdef ENABLE_PID_CLEANER
#include "pidclean.h"
#endif
#include "signals.h"
#include "runtime_limit.h"
#include "info.h"
#include "print.h"

enum Break { BREAK, NOBREAK, CLOSE };

/* Prototypes */
static void server_loop(int ls);

static enum Break client_read(int index);

static void end_server(int ls);

static void s_newjob_ok(int index);

static void s_newjob_nok(int index);

static void clean_after_client_disappeared(int socket, int index);

/* Copy the work-tree authorization fields out of the wire message into
 * NUL-terminated storage. The arrays are fixed-size on the wire, so a hostile
 * client could send 128 non-NUL bytes; every later strcmp()/strlen() must see a
 * terminated string. Malformed (unterminated) fields are treated as absent. */
static struct WorkTreeAuth auth_from_msg(const struct Msg *m) {
  static char tag[LT_WORK_TREE_MAX];
  static char credential[LT_CREDENTIAL_MAX];
  struct WorkTreeAuth a;
  size_t n;

  n = strnlen(m->auth.work_tree, sizeof(m->auth.work_tree));
  if (n >= sizeof(tag))
    n = 0;
  memcpy(tag, m->auth.work_tree, n);
  tag[n] = '\0';

  n = strnlen(m->auth.credential, sizeof(m->auth.credential));
  if (n >= sizeof(credential))
    n = 0;
  memcpy(credential, m->auth.credential, n);
  credential[n] = '\0';

  a.tag = tag;
  a.unlock = m->auth.unlock;
  a.credential = credential;
  return a;
}

/* A client reports its terminal width so the server can size the command
 * column. Old, buggy or hostile clients can send anything (0, negatives, or
 * garbage like 65535); clamp it so one LIST cannot balloon the listing. */
static int clamp_term_width(int width) {
  if (width < 20 || width > 1000)
    return 80;
  return width;
}

/* Globals */
static struct Client_conn client_cs[MAXCONN];
static int nconnections;
static char *path;
static int max_descriptors;

/* A job with a live client connection must only be finished by that client
 * (ENDJOB) or by clean_after_client_disappeared(). Otherwise the dead-PID
 * reaper in s_update_slots_usage() can finish a short-lived job whose child
 * exited but whose client has not sent ENDJOB yet; the late ENDJOB would then
 * finish the job a second time and kill the server. */
int server_has_client_for_job(int jobid) {
  int i;
  for (i = 0; i < nconnections; i++) {
    if (client_cs[i].hasjob && client_cs[i].jobid == jobid)
      return 1;
  }
  return 0;
}

static void s_send_version(int s) {
  struct Msg m = default_msg();

  m.type = VERSION;
  m.u.version = PROTOCOL_VERSION;

  send_msg(s, &m);
}




/* Set by the SIGTERM handler, acted on in server_loop(). */
static volatile sig_atomic_t got_sigterm = 0;

static void sigterm_handler(int n) {
  (void)n;
  /* A signal handler may only touch async-signal-safe functions. The old
   * handler called warning()/joblist_dump()/exit() here, i.e. malloc(),
   * stdio and atexit handlers: a SIGTERM arriving in the middle of a malloc
   * could leave the heap or the arena lock in an inconsistent state and the
   * process died later with "corrupted size vs. prev_size" far from the
   * cause. Record the request and do the work from the main loop. */
  got_sigterm = 1;
  /* The main loop notices within one select() tick, but it can also be blocked
   * inside a client read. Never let shutdown hang: the alarm is the hard
   * stop (see sigalrm_handler), and alarm() is async-signal-safe. */
  alarm(3);
}

/* Hard stop if the graceful path could not run (blocked client read). */
static void sigalrm_handler(int n) {
  (void)n;
  /* unlink() is async-signal-safe: do not leave a stale socket behind. */
  if (path != NULL)
    unlink(path);
  _exit(EXIT_FAILURE);
}

/* Normal-context shutdown: dump the job list if asked to, remove the socket
 * and exit. Runs at most one second after the signal (server_loop's select()
 * timeout). */
static void server_shutdown(void) {
  const char *dumpfilename = getenv("LT_SAVELIST");
  int fd;

#ifdef ENABLE_PID_CLEANER
  pidclean_stop();
#endif
#ifdef LT_GPU
  gpu_shutdown();
#endif

  if (dumpfilename != NULL) {
    fd = open(dumpfilename, O_WRONLY | O_APPEND | O_CREAT, 0600);
    if (fd != -1) {
      joblist_dump(fd);
      close(fd);
    } else
      warning("The LT_SAVELIST file \"%s\" cannot be opened", dumpfilename);
  }

  /* path was initialised before the handler was installed */
  if (path != NULL)
    unlink(path);
  exit(EXIT_FAILURE); /* sig = 1 */
}

static void set_socket_model(const char *path) { chmod(path, 0777); }

/* LT_LOGFILE_PATH names the per-job audit log FILE. Create its parent
 * directory (mkdir -p, best effort) so a fresh install works without manual
 * setup; write_logfile() appends to the file itself when a job starts. */
static void initialize_log_dir() {
  const struct LtGlobalConfig *cfg = config_global();
  const char *p = config_resolve_path(cfg->logfile_path);
  char dir[1024];
  const char *slash;
  size_t n;

  if (p == NULL) {
    warning("Cannot resolve LT_LOGFILE_PATH");
    return;
  }
  slash = strrchr(p, '/');
  if (slash == NULL || slash == p) {
    snprintf(dir, sizeof(dir), ".");
  } else {
    n = (size_t)(slash - p);
    if (n >= sizeof(dir)) n = sizeof(dir) - 1;
    memcpy(dir, p, n);
    dir[n] = '\0';
  }

  {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *q = tmp + 1; *q; q++) {
      if (*q != '/') continue;
      *q = '\0';
      if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        warning("cannot create log directory '%s': %s", tmp, strerror(errno));
        *q = '/';
        return;
      }
      *q = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
      warning("cannot create log directory '%s': %s", tmp, strerror(errno));
  }
}

static void install_sigterm_handler() {
  struct sigaction act;

  act.sa_handler = sigterm_handler;
  /* Reset the mask */
  memset(&act.sa_mask, 0, sizeof(act.sa_mask));
  act.sa_flags = 0;

  sigaction(SIGTERM, &act, NULL);

  /* Fallback for the case where server_loop() cannot run its shutdown path
   * (blocked reading from a stalled client): SIGTERM arms alarm(3). */
  act.sa_handler = sigalrm_handler;
  sigaction(SIGALRM, &act, NULL);
}

/* fd_set-based select() cannot represent descriptors >= FD_SETSIZE: FD_SET()
 * writes past the end of the bitmap instead of failing. So the connection cap
 * must leave room for MARGIN *and* stay strictly below FD_SETSIZE, otherwise a
 * high LT_MAXCONN (the 8192 hard limit is well above 1024) silently corrupts
 * the server loop's stack. `max > FD_SETSIZE` was the wrong comparison: it let
 * exactly FD_SETSIZE through, and FD_SETSIZE-1 is still out of range for the
 * listen socket plus the accepted ones. */
static int get_max_descriptors() {
  const int MARGIN = 5; /* stdin, stderr, listen socket, and whatever */
  int max;
  struct rlimit rlim;
  int res;

  max = config_global()->max_conn;

  if (max > FD_SETSIZE - MARGIN)
    max = FD_SETSIZE - MARGIN;

  /* I'd like to use OPEN_MAX or NR_OPEN, but I don't know if any
   * of them is POSIX compliant */

  res = getrlimit(RLIMIT_NOFILE, &rlim);
  if (res != 0)
    warning("getrlimit for open files");
  else {
    if (max > (int)rlim.rlim_cur - MARGIN)
      max = (int)rlim.rlim_cur - MARGIN;
  }

  if (max < 1)
    error("Too few opened descriptors available");

  return max;
}

/*
static void check_jobDB() {
  struct Job* p;
  for (int i = 0; i < jobDB_num; i++) {
    p = jobDB_Jobs[i];
    if (p->pid != 0 && s_check_running_pid(p->pid) != 1) {
      struct Result r = default_result();

      r.errorlevel = -1;
      r.died_by_signal = 1;
      r.signal = SIGKILL;
      r.user_sec = 0;
      r.system_sec = 0;
      r.real_sec = 0;
      r.skipped = 0;

      // warning("JobID %i quit while running.", jobid);
      job_finished(&r, p->jobid);
      check_notify_list(p->jobid);

      jobDB_num--;
      jobDB_Jobs[i] = jobDB_Jobs[jobDB_num];
      return;
    }
  }
}
*/

/*
int s_add_connection(int jobid, int socket, int hasjob, int uid) {
  if (nconnections < MAXCONN) {
    client_cs[nconnections].jobid = jobid;
    client_cs[nconnections].socket = socket;
    client_cs[nconnections].hasjob = hasjob;
    client_cs[nconnections].uid = uid;
    nconnections++;
    return 0;
  } else {
    return 1;
  }
}
*/

void server_main(int notify_fd, char *_path) {
  int ls;
  struct sockaddr_un addr;
  int res;
  char *dirpath;
  signal(SIGCLD, SIG_IGN);
  signal(SIGCHLD, SIG_IGN);

  process_type = SERVER;

  /* Diagnostic output goes to stdout, which systemd captures through a pipe
   * and therefore block-buffers. On a heap abort (glibc "corrupted size vs.
   * prev_size") the pending buffer is lost, so the last lines before the
   * crash never reach the journal -- and those are the interesting ones.
   * Line buffering costs one write per message and keeps the context. */
  setvbuf(stdout, NULL, _IOLBF, 0);

  max_descriptors = get_max_descriptors();
  /* Arbitrary limit, that will block the enqueuing, but should allow space
   * for usual local-tasker queries */
  max_jobs = max_descriptors - 5;

  path = _path;

  /* Move the server to the socket directory */
  dirpath = malloc(strlen(path) + 1);
  strcpy(dirpath, path);
  chdir(dirname(dirpath));
  free(dirpath);

  nconnections = 0;

  ls = socket(AF_UNIX, SOCK_STREAM, 0);
  if (ls == -1)
    error("cannot create the listen socket in the server");

  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, path);

  res = bind(ls, (struct sockaddr *)&addr, sizeof(addr));
  if (res == -1)
    error("Error binding.");

  res = listen(ls, 0);
  if (res == -1)
    error("Error listening.");

  // setup root user
  vec_init(&users_vec);
  struct User *root = (struct User *)calloc(1, sizeof(struct User));
  root->uid = 0;
  root->max_slots = 0;
  strcpy(root->name, "Root");
  vec_push(&users_vec, root);

  /* config.ini is the single source of truth: it was already loaded and
   * validated before this point (see main.c), so every setting below comes
   * from one inspectable file rather than a mix of environment variables. */
  {
    const struct LtGlobalConfig *cfg = config_global();
    set_server_logfile();
    read_user_file(NULL);          /* builds the user table from the config */
    set_socket_model(_path);

    install_sigterm_handler();

    s_set_max_slots(0, cfg->slots);
    error_file_banner(path);
  }

  initialize_log_dir();
  cgroups_clean_all_finished();
#ifdef CGROUP_V2
  cgroups_v2_init();
#else
  cgroups_v1_init();
#endif
#ifdef LT_CPU_BIND
  cpu_bind_init();
  /* --no-bind 服务器级关闭 */
  if (command_line.no_cpu_binding)
      cpu_bind_set_disabled(1);
  if (command_line.no_bind_defrag)
      cpu_bind_set_defrag_disabled(1);
  /* 若 max_slots 超过可绑核总数，降低到可用值 */
  if (cpu_bind_enabled()) {
      int total_cpus = 0;
      for (int i = 0; i < sys_topology.num_nodes; i++)
          total_cpus += sys_topology.nodes[i].num_cores;
      if (max_slots > total_cpus) {
          printf("max_slots %d > total_cpus %d, capping to %d\n",
                 max_slots, total_cpus, total_cpus);
          s_set_max_slots(0, total_cpus);
      }
  }
#endif

  /* Lightweight resource monitoring: CPU via cgroups at job end, RSS via a
   * low-frequency poller. Purely optional — jobs run normally without it. */
  resource_init();

#ifdef LT_GPU
  /* Discover GPU devices, validate [GPU.config], ensure the shared MPS
   * service and resolve per-user GPU quotas. A failure (no GPU, NVML missing,
   * ...) is not fatal: the server keeps running for CPU jobs and GPU requests
   * are rejected by gpu_validate_request()/gpu_job_allocate(). */
  if (gpu_init() != 0)
      warning("GPU initialization failed; GPU jobs will be rejected");
  gpu_user_quota_load_all();
#endif

  if (notify_fd != 0)
    notify_parent(notify_fd);

  if (open_sqlite() != 0) {
    error("Cannot open sqlite database");
  }
  init_jobs();
  jobsort_flag = 0; /* queue order is FIFO; kept for --sort compatibility */

  /* Try to get stored counter from Global table */
  int stored = get_jobids_DB();
  if (stored > 0) {
      jobids = stored;
  } else {
      s_init_jobids(config_global()->first_jobid);
  }

  s_read_sqlite();
  s_update_slots_usage();
#ifdef LT_CPU_BIND
  cgroups_restore_all_cpu_bind();
#endif
#ifdef LT_GPU
  /* Re-apply the GPU device-access cgroup policy (CPU jobs denied all GPU
   * devices, GPU jobs limited to their restored assignments). */
  gpu_cgroups_restore_active();
#endif
#ifdef ENABLE_PID_CLEANER
  /* Background MPI PID Cleaner: only started when [pidclean.mpi] has a
   * non-empty path whitelist. */
  pidclean_start(config_pidclean());
#endif
#ifdef LT_GPU
  /* Independent GPU memory-monitoring thread. The main thread consumes its
   * measurements via gpu_tick() in server_loop(). */
  gpu_monitor_start();
#endif
  printf("Start main server loops...\n");
  server_loop(ls);
}

static void server_loop(int ls) {
  fd_set readset;
  int i;
  int maxfd;
  int keep_loop = 1;

  while (keep_loop) {
#ifdef ENABLE_PID_CLEANER
    /* Publish a fresh active-job snapshot for the background cleaner. */
    pidclean_refresh_jobs();
#endif
    /* Deferred SIGTERM (see sigterm_handler): everything that needs malloc or
     * stdio happens here, in normal context. */
    if (got_sigterm)
      server_shutdown();

    FD_ZERO(&readset);
    maxfd = 0;
    /* If we can accept more connections, go on.
     * Otherwise, the system block them (no accept will be done). */
    if (nconnections < max_descriptors) {
      FD_SET(ls, &readset);
      maxfd = ls;
    }

    for (i = 0; i < nconnections; ++i) {
      FD_SET(client_cs[i].socket, &readset);
      if (client_cs[i].socket > maxfd)
        maxfd = client_cs[i].socket;
    }

    {
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        int selres = select(maxfd + 1, &readset, NULL, NULL, &tv);

        /* A signal (SIGTERM, SIGCHLD...) interrupts the wait. The fd sets are
         * not reliable then, so report "nothing ready" instead of acting on
         * them: the old code ignored the return value and could then call
         * accept() on an interrupted set, blocking the server forever. */
        if (selres < 0) {
            if (errno == EINTR)
                continue;
            error("select failed");
        }
        if (selres == 0)
            FD_ZERO(&readset);
    }
    if (FD_ISSET(ls, &readset)) {
      int cs;
      // wait the connection
      cs = accept(ls, NULL, NULL);
      if (cs == -1)
        error("Accepting from %i", ls);

      
      struct ucred scred;
      unsigned int len = sizeof(struct ucred);
      if (getsockopt(cs, SOL_SOCKET, SO_PEERCRED, &scred, &len) == -1)
        error("cannot read peer credentials from %i", cs);
      
      client_cs[nconnections].hasjob = 0;
      client_cs[nconnections].socket = cs;

      client_cs[nconnections].user = find_user_by_uid(scred.uid);

      /* Only users explicitly listed in config.ini ([user:NAME], plus
       * [user:root] for uid 0) may connect. Unknown UIDs are rejected below. */

      if (client_cs[nconnections].user == NULL) {
        printf("Unauthorized connection from UID: %d, please check the user configuration file\n", scred.uid);
        struct Msg m = default_msg();
        m.type = ERROR_INFO;
        char buf[128];
        sprintf(buf, "Unauthorized connection from UID: %d\n", scred.uid);
        m.u.size = strlen(buf) + 1;
        send_msg(cs, &m);
        send_bytes(cs, buf, m.u.size);
        close(cs);
      } else {
        nconnections++;
      }
    }

    for (i = 0; i < nconnections; ++i) {
      if (FD_ISSET(client_cs[i].socket, &readset)) {
        enum Break b;
        b = client_read(i);
        /* Check if we should break */
        if (b == CLOSE) {
          warning("Closing");
          /* On unknown message, we close the client,
             or it may hang waiting for an answer */
          // printf("close to jobid %d nconnections = %d/%d\n", client_cs[i].jobid, i, nconnections);
          clean_after_client_disappeared(client_cs[i].socket, i);
        } else if (b == BREAK) {
          keep_loop = 0;
        }
      } else {
        /*
        if (client_cs[i].hasjob && check_running_dead(client_cs[i].jobid) == 1) {
          clean_after_client_disappeared(client_cs[i].socket, i);
        }
        */
      }
    } // nconnections

    { /* Periodic health check for RUNNING jobs — every ~10 seconds */
        static int health_ticks = 0;
        health_ticks++;
        if (health_ticks >= 10) {
            health_ticks = 0;
            s_check_running_health();
        }
    }

    /* Low-frequency RSS sampling (LT_RSS_INTERVAL, default 5 s). The sampler
     * keeps its own per-job clock, so a one-second tick costs little. */
    resource_sample_periodic();

    { /* One-time cleanup of orphan QUEUED jobs — ~30 minutes after server start */
        static int cleanup_done = 0;
        static time_t cleanup_start = 0;
        if (!cleanup_done) {
            if (cleanup_start == 0)
                cleanup_start = get_monotonic_sec();
            else if (get_monotonic_sec() - cleanup_start > 1800) {
                s_cleanup_orphan_queued();
                cleanup_done = 1;
            }
        }
    }

    /* Wall-time enforcement must not depend on a client polling the server
     * (s_update_slots_usage() is only reached from request handlers). Run a
     * cheap scan once per select() timeout, i.e. every second, before
     * dispatching so slots freed by a relegate are reused immediately. */
    {
        static time_t last_timeout_scan = 0;
        time_t now = get_monotonic_sec();
        if (now != last_timeout_scan) {
            last_timeout_scan = now;
            s_check_timeouts_periodic();
        }
    }

#ifdef LT_GPU
    /* Main-thread GPU tick: merge monitor measurements into active jobs,
     * apply the overuse policy (increase/kill) and persist max usage. It runs
     * even when no client is connected. */
    gpu_tick();
#endif

    next_run_job();
    s_check_holdon();
  } // end of while (keep_loop)

  end_server(ls);
}

static void end_server(int ls) {
#ifdef ENABLE_PID_CLEANER
  pidclean_stop();
#endif
#ifdef LT_GPU
  /* Stop the monitor thread before destroying jobs / closing SQLite. */
  gpu_shutdown();
#endif
  close(ls);
  unlink(path);
  destroy_jobs();
  close_sqlite();
  /* This comes from the parent, in the fork after server_main.
   * This is the last use of path in this process.*/
  free(path);
}

static void remove_connection(int index) {
  int i;

  /* A connection may still be registered as a --wait-time/-w notification
   * waiter (e.g. the client timed out and moved on to INFO on the same
   * socket). Drop its waiter entry before its descriptor is reused. */
  s_remove_notification(client_cs[index].socket);

  if (client_cs[index].hasjob) {
    s_delete_job(client_cs[index].jobid);
  }

  for (i = index; i < (nconnections - 1); ++i) {
    memcpy(&client_cs[i], &client_cs[i + 1], sizeof(client_cs[0]));
  }
  nconnections--;
}


static void clean_after_client_disappeared(int socket, int index) {
  /* Act as if the job ended. */
  int jobid = client_cs[index].jobid;
  if (client_cs[index].hasjob) {
    struct Job *p = findjob(jobid);

    if (p && (p->state == RUNNING || p->state == PAUSE)) {
        /* Running job — kill orphaned child, mark finished */
        if (p->pid > 0) {
            kill(-(p->pid), SIGTERM);
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
            for (int i = 0; i < 10; i++) {
                if (kill(p->pid, 0) != 0) break;
                nanosleep(&ts, NULL);
            }
            if (kill(p->pid, 0) == 0)
                kill(-(p->pid), SIGKILL);
        }

        struct Result r = default_result();
        r.errorlevel = -1;
        r.died_by_signal = 1;
        r.signal = SIGKILL;
        r.user_sec = 0;
        r.system_sec = 0;
        r.real_sec = 0;
        r.skipped = 0;

        warning("JobID %i quit while running.", jobid);
        job_finished(&r, jobid);
    } else if (p) {
        /* Queued/delink job — just remove from queue */
        warning("JobID %i removed (client disconnected before running).", jobid);
        s_delete_job(jobid);
    }

    client_cs[index].hasjob = 0;
  } else
    /* If it doesn't have a running job,
     * it may well be a notification */
    s_remove_notification(socket);

  close(socket);
  remove_connection(index);
}


static void s_remove_all_queues(struct User *user,
                                const struct WorkTreeAuth *auth) {
  int i = 0;
  while (i < nconnections) {
    if (user == USER(0) || client_cs[i].user == user) {
      /* A queued job protected by another work-tree must survive `-T`, just
       * like a running one. Untagged jobs and the caller's own tree pass. */
      struct Job *job = findjob(client_cs[i].jobid);
      char err[256];
      if (job != NULL
          && !work_tree_job_allowed(job, user, auth, err, sizeof(err))) {
        i++;
        continue;
      }
      if (job_is_running(client_cs[i].jobid) != 1) {
        clean_after_client_disappeared(client_cs[i].socket, i);
      } else {
        i++;
      }
    } else {
      i++;
    }
  }
}

static enum Break client_read(int index) {
  // printf("client_read(%d)\n", index);

  struct Msg m = default_msg();
  int s;
  int res;

  s = client_cs[index].socket;
  /* Read the message */
  res = recv_msg(s, &m);
  if (res == -1) {
    warning("client recv failed");
    clean_after_client_disappeared(s, index);
    return NOBREAK;
  } else if (res == 0) {
    clean_after_client_disappeared(s, index);
    return NOBREAK;
  } else if (res != (int)sizeof(m)) {
    /* Truncated message: the client died in the middle of a request. Never
     * interpret a half-filled struct (its fields are not trustworthy). */
    warning("client sent a truncated message (%i/%i bytes)",
            res, (int)sizeof(m));
    clean_after_client_disappeared(s, index);
    return NOBREAK;
  }
  // printf("client_read(%d), m.type = %d\n", index, m.type);
  struct User *user = client_cs[index].user;
  struct WorkTreeAuth auth = auth_from_msg(&m);

  /* Time-out unlock */
  if (user_locker != NULL) {
    time_t dt = get_monotonic_sec() - locker_time;
    if (user_locker->uid == 0) {
      if (dt > DEFAULT_ROOT_LOCK_TIME) user_locker = NULL;
    } else {
      if (dt > DEFAULT_USER_LOCK_TIME) user_locker = NULL;
    }
  }


  /* Process message */
  switch (m.type) {
  case REFRESH_USERS:
    if (user == USER(0)) {
      s_refresh_users(s);
    }
    close(s);
    remove_connection(index);
    break;
  case LOCK_SERVER:
    s_lock_server(s, user);
    close(s);
    remove_connection(index);
    break;
  case UNLOCK_SERVER:
    s_unlock_server(s, user);
    close(s);
    remove_connection(index);
    break;
  case HOLD_JOB:
    s_hold_job(s, m.jobid, user, &auth);
    close(s);
    remove_connection(index);
    break;
  case CONT_JOB:
    s_cont_job(s, m.jobid, user, &auth);
    close(s);
    remove_connection(index);
    break;
  case REQUEUE_JOB:
    s_requeue_job(s, m.jobid, user, &auth);
    close(s);
    remove_connection(index);
    break;
  case SUSPEND_USER:
    // Root, uid in m.jobid
    if (user == USER(0)) {
      if (m.jobid != 0) {
        struct User *target = find_user_by_uid((uid_t)m.jobid);
        s_suspend_user(s, target, user, &auth);
        s_user_status(s, target);
      } else {
        s_suspend_user_all(s, user, &auth);
        s_user_status_all(s);
      }
    } else {
      s_suspend_user(s, user, user, &auth);
      s_user_status(s, user);
    }
    close(s);
    remove_connection(index);
    break;
  case RESUME_USER:
    if (user == USER(0)) {
      if (m.jobid != 0) {
        struct User *target = find_user_by_uid((uid_t)m.jobid);
        s_resume_user(s, target, user, &auth);
        s_user_status(s, target);
      } else {
        s_resume_user_all(s, user, &auth);
        s_user_status_all(s);
      }
    } else {
      s_resume_user(s, user, user, &auth);
      s_user_status(s, user);
    }
    close(s);
    remove_connection(index);
    break;
  case KILL_SERVER:
    if (user == USER(0))
      return BREAK; /* break in the parent*/
    break;
  case NEWJOB:
    if (s_check_locker(user) == 1) { break; }

    if (user == NULL) {
      struct Msg m = default_msg();
      m.type = NEWJOB_PID_NOK;
      send_msg(s, &m);
      break;
    }

    // start a new job in servers
    client_cs[index].jobid = s_newjob(s, &m, user);
    client_cs[index].hasjob = 1;

    if (client_cs[index].jobid == -1) {
      s_newjob_nok(index);
      client_cs[index].hasjob = 0;
      clean_after_client_disappeared(s, index);
      break;
    }
    if (!job_is_holding_client(client_cs[index].jobid))
      s_newjob_ok(index);
    else if (!m.u.newjob.wait_enqueuing) {
      s_newjob_nok(index);
      clean_after_client_disappeared(s, index);
    }
    break;
  case RUNJOB_OK: {
    char *buffer = 0;
    if (m.u.output.store_output) {
      int namesize = m.u.output.ofilename_size;
      /* Receive the output filename */
      buffer = (char *)malloc(namesize > 0 ? (size_t)namesize : 1);
      if (buffer == NULL) {
        warning("Cannot allocate the output filename buffer");
        clean_after_client_disappeared(s, index);
        return NOBREAK;
      }
      res = recv_bytes(s, buffer, namesize);
      if (res != namesize) {
        /* The client vanished mid-request: abandon this job instead of
         * killing the whole server. */
        warning("Reading the ofilename: short read (%i/%i)", res, namesize);
        free(buffer);
        clean_after_client_disappeared(s, index);
        return NOBREAK;
      }
    }
    if (m.u.output.pid > 0)
      s_process_runjob_ok(client_cs[index].jobid, buffer, m.u.output.pid);
    else
      free(buffer);
  } break;
  case KILL_ALL:
      s_kill_all_jobs(s, user, &auth);
      s_remove_all_queues(user, &auth);
      /* TODO to remove the queued jobs
      for (int i = 0; i < nconnections; i++) {
        client_cs[].hasjob = 0;
        clean_after_client_disappeared(s, index);
      }
      */
  case LIST:
    term_width = clamp_term_width(m.u.list.term_width);
    s_list(s, user, m.u.list.list_format, m.jobid, &auth,
#ifdef LT_GPU
           m.u.list.gpu_detail
#else
           0
#endif
    );

    /* We must actively close, meaning End of Lines */
    close(s);
    remove_connection(index);
    break;
  case LIST_ALL:
    term_width = clamp_term_width(m.u.list.term_width);
    s_list(s, 0, m.u.list.list_format, m.jobid, &auth, 0); // list all

    /* We must actively close, meaning End of Lines */
    close(s);
    remove_connection(index);
    break;
  case INFO:
    s_job_info(s, m.jobid);
    close(s);
    remove_connection(index);
    break;
  case LAST_ID:
    s_send_last_id(s);
    break;
  case GET_LABEL:
    s_get_label(s, m.jobid);
    break;
  case ADD_WTIME:
    if (user == USER(0)) {
      s_add_wtime(s, m.jobid, m.u.newjob.wall_time);
    }
    close(s);
    remove_connection(index);
    break;
  case GET_CMD:
    s_send_cmd(s, m.jobid);
    break;
  case RECONNECT:
    {
        struct Job *jp = get_job(m.jobid);
        struct Msg resp = default_msg();
        resp.jobid = m.jobid;

        /* Reject already-finished jobs — client must exit */
        if (jp == NULL || jp->state == FINISHED || jp->state == SKIPPED) {
            resp.type = ERROR_INFO;
            send_msg(s, &resp);
            break;
        }
        printf("RECONNECT %d for %s\n", jp->jobid, jstate2string(jp->state));

        /* Accept QUEUED, DELINK, RUNNING, PAUSE (frozen job restored by a
         * server restart still needs its client for ENDJOB after --cont) and
         * ABNORMAL (still alive, needs ENDJOB), plus LOCKED/WAIT. */
        if ((jp->state == QUEUED || jp->state == DELINK
             || jp->state == RUNNING || jp->state == PAUSE
             || jp->state == ABNORMAL || jp->state == LOCKED
             || jp->state == WAIT)
            && jp->user == user) {

            /* pid == 0 means "I never started" — match any state;
               pid > 0 requires exact match to prevent hijacking */
            if (jp->pid != 0 && jp->pid != m.u.reconnect.pid
                && m.u.reconnect.pid != 0)
            {
                resp.type = ERROR_INFO;
                send_msg(s, &resp);
                break;
            }

            /* ── Clear the old connection so it won't clean up the job ── */
            for (int c = 0; c < nconnections; c++) {
                if (c != index && client_cs[c].hasjob
                    && client_cs[c].jobid == m.jobid) {
                    client_cs[c].hasjob = 0;
                }
            }

            if (jp->state == DELINK) {
                jp->state = RUNNING;
                check_notify_list(jp->jobid);
            }
            jp->client_socket = s;
            client_cs[index].hasjob = 1;
            client_cs[index].jobid = m.jobid;

            resp.type = RECONNECT_OK;
            send_msg(s, &resp);

            /* If the job was already marked RUNNING but the client never
               received RUNJOB (pid == 0), re-send RUNJOB so the client
               can start executing immediately. */
            if (jp->state == RUNNING && jp->pid == 0) {
                s_send_runjob(s, jp->jobid);
            }
        } else {
            resp.type = ERROR_INFO;
            send_msg(s, &resp);
        }
    }
    break;
  case ENDJOB: {
    int jobid = client_cs[index].jobid;
    struct Job *jp;
    struct Msg resp = default_msg();

    /* A duplicate or late ENDJOB (the job may already have been finished by
     * the dead-PID reaper or by disconnect cleanup) must not call
     * job_finished() a second time: that used to abort the whole server. */
    jp = findjob(jobid);
    if (client_cs[index].hasjob && jp != NULL
        && jp->state != FINISHED && jp->state != SKIPPED) {
        job_finished(&m.u.result, jobid);
    } else {
        warning("Ignoring duplicate or late ENDJOB for jobid %i", jobid);
    }

    /* Always answer, even for a duplicate: the client blocks on ENDJOB_OK and
     * would otherwise reconnect in a loop. Only a real ENDJOB_OK carries
     * finish_info; keep the remaining union fields zero otherwise. */
    jp = get_job(jobid);
    resp.type = ENDJOB_OK;
    resp.jobid = jobid;
    if (jp) {
        resp.u.finish_info.real_sec = jp->result.real_sec;
        resp.u.finish_info.user_sec = jp->result.user_sec;
        resp.u.finish_info.system_sec = jp->result.system_sec;
        resp.u.finish_info.pause_duration = jp->info.pause_duration;
        resp.u.finish_info.start_time = jp->info.start_time;
        resp.u.finish_info.enqueue_time = jp->info.enqueue_time;
        resp.u.finish_info.end_time = jp->info.end_time;
        resp.u.finish_info.num_slots = jp->num_slots;
    }
    send_msg(s, &resp);

    /* We don't want this connection to do anything
     * more related to the jobid, secially on remove_connection
     * when we receive the EOC. */
    client_cs[index].hasjob = 0;
    client_cs[index].jobid = 0;
    break;
  }
  case CLEAR_FINISHED:
    s_clear_finished(user, &auth);
    break;
  case CLEAR_FINISHED_JOBS:
    s_clear_finished_jobs(s, user, m.u.clear_finished_jobs.confirm,
                          m.u.clear_finished_jobs.clear_tagged);
    if (m.u.clear_finished_jobs.confirm) {
      close(s);
      remove_connection(index);
    }
    break;
  case ASK_OUTPUT:
    s_send_output(s, m.jobid, user, &auth, m.auth.for_kill);
    break;
  case REMOVEJOB: {
    int went_ok;
    /* Will update the jobid. If it's -1, will set the jobid found */
    went_ok = s_remove_job(s, &m.jobid, user, &auth);
    if (went_ok) {
      int i;
      for (i = 0; i < nconnections; ++i) {
        if (client_cs[i].hasjob && client_cs[i].jobid == m.jobid) {
          close(client_cs[i].socket);

          /* So remove_connection doesn't call s_removejob again */
          client_cs[i].hasjob = 0;

          /* We don't try to remove any notification related to
           * 'i', because it will be for sure a local-tasker client for a job */
          remove_connection(i);
        }
      }
    }
  } break;
  case WAITJOB:
    s_wait_job(s, m.jobid);
    break;
  case WAIT_RUNNING_JOB:
    s_wait_running_job(s, m.jobid);
    break;
  case WAIT_STATE:
    s_wait_state(s, m.jobid);
    break;
  case COUNT_RUNNING:
    s_count_running_jobs(s, user, &auth);
    break;
  case URGENT: {
    struct User *job_user = s_get_job_user(m.jobid);
    if (user == USER(0) || user == job_user) {
      s_move_urgent(s, m.jobid, user, &auth);
    }
    if (jobsort_flag)
      s_sort_jobs();
    close(s);
    remove_connection(index);
    break;
  }
  case SET_MAX_SLOTS:
    if (user == USER(0))
      s_set_max_slots(s, m.u.max_slots);
    close(s);
    remove_connection(index);
    break;
  case RESET_SLOTS:
    if (user == USER(0))
      s_reset_slots(s, m.u.max_slots);
    else
      send_list_line(s, "Error: only root can reset slots\n");
    close(s);
    remove_connection(index);
    break;
  case GET_MAX_SLOTS:
    s_get_max_slots(s);
    break;
  case SWAP_JOBS:
    if (user == USER(0)) {
      s_swap_jobs(s, m.u.swap.jobid1, m.u.swap.jobid2, user, &auth);
    } else {
      struct User *job1_user = s_get_job_user(m.u.swap.jobid1);
      struct User *job2_user = s_get_job_user(m.u.swap.jobid2);
      if (user == job1_user && user == job2_user) {
        s_swap_jobs(s, m.u.swap.jobid1, m.u.swap.jobid2, user, &auth);
      }
    }
    if (jobsort_flag)
      s_sort_jobs();
    close(s);
    remove_connection(index);
    break;
  case GET_STATE:
    s_send_state(s, m.jobid);
    break;
  case GET_ENV:
    s_get_env(s, m.u.size);
    break;
  case SET_ENV:
    s_set_env(s, m.u.size);
    break;
  case UNSET_ENV:
    s_unset_env(s, m.u.size);
    break;
  case FIND_PID: {
    struct Msg reply = default_msg();
    reply.type = FIND_PID_RESULT;
    reply.jobid = s_find_pid(m.u.find_pid.pid, m.u.find_pid.deep);
    send_msg(s, &reply);
    break;
  }
  case BIND_OFF:
    if (user == USER(0)) {
#ifdef LT_CPU_BIND
        cpu_bind_set_disabled(1);
        printf("[BIND] CPU binding disabled by root\n");
#endif
    }
    close(s);
    remove_connection(index);
    break;
  case BIND_ON:
    if (user == USER(0)) {
#ifdef LT_CPU_BIND
        cpu_bind_set_disabled(0);
        printf("[BIND] CPU binding enabled by root\n");
#endif
    }
    close(s);
    remove_connection(index);
    break;
  case GET_VERSION:
    s_send_version(s);
    break;
  case GET_CREDENTIAL: {
    /* Only ever reveal the caller's own credential (SO_PEERCRED decides who
     * the caller is); this is a usability helper for the auto-generated
     * "user:<name>" value, not an authentication bypass. */
    char line[LT_CREDENTIAL_MAX + 16];
    if (user == NULL)
      snprintf(line, sizeof(line), "Error: unknown user\n");
    else
      snprintf(line, sizeof(line), "%s\n", user->credential);
    send_list_line(s, line);
    close(s);
    remove_connection(index);
    break;
  }
  case UNLOCK_TAG: {
    /* Standalone action: its only effect is removing the job's work-tree tag.
     * It is not a bypass for pause/kill/... (those are rejected in the CLI if
     * combined with --unlock-tag). */
    struct Job *jp = get_job(m.jobid);
    char line[256];
    char err[256];
    if (jp == NULL) {
      snprintf(line, sizeof(line), "Error: cannot find job [%d]\n", m.jobid);
    } else if (!work_tree_clear_allowed(user, &auth, err, sizeof(err))) {
      snprintf(line, sizeof(line), "%s", err);
    } else if (!work_tree_job_has_tag(jp)) {
      snprintf(line, sizeof(line), "Job [%d] has no work-tree tag.\n",
               m.jobid);
    } else if (set_work_tree_DB(jp->jobid,
                                findjob(jp->jobid) != NULL ? "Jobs"
                                                          : "Finished",
                                "") != 0) {
      snprintf(line, sizeof(line),
               "Error: cannot persist the work-tree change for job [%d].\n",
               m.jobid);
    } else {
      free(jp->work_tree);
      jp->work_tree = NULL;
      snprintf(line, sizeof(line), "Removed work-tree tag from job [%d].\n",
               m.jobid);
    }
    send_list_line(s, line);
    close(s);
    remove_connection(index);
    break;
  }
  default:
    /* Command not supported */
    /* On unknown message, we close the client,
       or it may hang waiting for an answer */
    warning("Unknown message: %i", m.type);
    return CLOSE;
  }

  return NOBREAK; /* normal */
}

static void s_newjob_ok(int index) {
  int s;
  struct Msg m = default_msg();

  if (!client_cs[index].hasjob)
    error("Run job of the client %i which doesn't have any job", index);

  s = client_cs[index].socket;

  m.type = NEWJOB_OK;
  m.jobid = client_cs[index].jobid;

  send_msg(s, &m);
}

static void s_newjob_nok(int index) {
  int s;
  struct Msg m = default_msg();

  if (!client_cs[index].hasjob)
    error("Run job of the client %i which doesn't have any job", index);

  s = client_cs[index].socket;

  m.type = NEWJOB_NOK;

  send_msg(s, &m);
}

static void dump_conn_struct(FILE *out, const struct Client_conn *p) {
  fprintf(out, "  new_conn\n");
  fprintf(out, "    socket %i\n", p->socket);
  fprintf(out, "    hasjob \"%i\"\n", p->hasjob);
  fprintf(out, "    jobid %i\n", p->jobid);
}

void dump_conns_struct(FILE *out) {
  int i;

  fprintf(out, "New_conns");

  for (i = 0; i < nconnections; ++i) {
    dump_conn_struct(out, &client_cs[i]);
  }
}
