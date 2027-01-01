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
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "main.h"
#include "client.h"
#include "sockpath.h"
#include "error.h"
#include "utils.h"
#include "env.h"
#include "execute.h"
#include "tail.h"
#include "runtime_limit.h"

static void c_end_of_job(const struct Result *res);

static void c_wait_job_send();

static void c_wait_running_job_send();

/* Copy the work-tree CLI options into a request. The server performs the real
 * checks; this only carries what the user asked for. */
static void fill_auth(struct Msg *m) {
  memset(&m->auth, 0, sizeof(m->auth));
  if (command_line.work_tree != NULL)
    snprintf(m->auth.work_tree, sizeof(m->auth.work_tree), "%s",
             command_line.work_tree);
  if (command_line.unlock_tag) {
    m->auth.unlock = 1;
    if (command_line.unlock_credential != NULL)
      snprintf(m->auth.credential, sizeof(m->auth.credential), "%s",
               command_line.unlock_credential);
  }
}

char *build_command_string() {
  return charArray_string(command_line.command.num, command_line.command.array);
}

void c_new_job() {
  // printf("new _job \n");
  struct Msg m = default_msg();
  char *new_command, path[2048];
  char *myenv;

  m.type = NEWJOB;
  fill_auth(&m); /* carries the optional work-tree tag for this job */

  getcwd(path, 2048);
  new_command = command_line.linux_cmd; // build_command_string();
  char* old_command = build_command_string();

  myenv = get_environment();

  /* global */
  m.jobid = command_line.jobid;
  m.u.newjob.command_size = strlen(new_command) + 1; /* add null */
  m.u.newjob.command_size_strip = strlen(new_command) - strlen(old_command);
  m.u.newjob.path_size = strlen(path) + 1; /* add null */
  if (myenv)
    m.u.newjob.env_size = strlen(myenv) + 1; /* add null */
  else
    m.u.newjob.env_size = 0;
  
  if (command_line.label)
    m.u.newjob.label_size = strlen(command_line.label) + 1; /* add null */
  else
    m.u.newjob.label_size = 0;


  m.u.newjob.store_output = command_line.store_output;
  m.u.newjob.depend_on_size = command_line.depend_on_size;
  m.u.newjob.should_keep_finished = command_line.should_keep_finished;
  m.u.newjob.command_size = strlen(new_command) + 1; /* add null */
  m.u.newjob.wait_enqueuing = command_line.wait_enqueuing;
  m.u.newjob.num_slots = command_line.num_slots;
  m.u.newjob.no_cpu_binding = command_line.no_cpu_binding;
  m.u.newjob.taskpid = command_line.taskpid;
  m.u.newjob.start_time = command_line.start_time;
  m.u.newjob.wall_time = command_line.wall_time;
  m.u.newjob.schedule_time = command_line.schedule_time;
#ifdef LT_GPU
  if (command_line.gpu_spec != NULL && command_line.gpu_spec[0] != '\0')
    m.u.newjob.gpu_spec_size = strlen(command_line.gpu_spec) + 1;
  else
    m.u.newjob.gpu_spec_size = 0;
#endif

  /* Send the message */
  send_msg(server_socket, &m);

  /* send dependencies */
  if (command_line.depend_on_size)
    send_ints(server_socket, command_line.depend_on,
              command_line.depend_on_size);

  /* Send the command */
  send_bytes(server_socket, new_command, m.u.newjob.command_size);

  /* Send the work dir */
  send_bytes(server_socket, path, m.u.newjob.path_size);

  /* Send the label */
  send_bytes(server_socket, command_line.label, m.u.newjob.label_size);

  /* Send the environment */
  send_bytes(server_socket, myenv, m.u.newjob.env_size);

#ifdef LT_GPU
  /* Send the GPU request string (after the environment) */
  if (m.u.newjob.gpu_spec_size > 0)
    send_bytes(server_socket, command_line.gpu_spec,
               m.u.newjob.gpu_spec_size);
#endif

  // free(new_command);
  free(myenv);
  free(old_command);
}

static void c_print_line(struct Msg* m) {
  char *buffer;
  buffer = (char *)malloc(m->u.size);
  recv_bytes(server_socket, buffer, m->u.size);
  printf("%s", buffer);
  free(buffer);
}

int c_wait_newjob_ok() {
  struct Msg m = default_msg();
  int res;

  res = recv_msg(server_socket, &m);
  if (res == -1)
    error("Error in wait_newjob_ok");
  if (m.type == NEWJOB_NOK) {
    exit(EXITCODE_QUEUE_FULL);
  }

  if (m.type == LIST_LINE) {
    c_print_line(&m);
    return c_wait_newjob_ok();
  }

  if (m.type == NEWJOB_PID_NOK) {
    fprintf(stderr, "Error: cannot create job\n");
    exit(1);
  }
  if (m.type != NEWJOB_OK)
    error("Error: the return type is not NEWJOB_OK");
  
  return m.jobid;
}

/* Try to reconnect to server. Returns 1 on success, 0 on failure. */
static int reconnect_to_server(void) {
    if (server_socket > 0) {
        close(server_socket);
        server_socket = -1;
    }
    for (int attempt = 0;; attempt++) {
        if (attempt > 0) sleep(5);

        int new_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (new_fd < 0) continue;

        char *sp = NULL;
        create_socket_path(&sp);
        struct sockaddr_un addr;
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, sp, sizeof(addr.sun_path) - 1);
        free(sp);

        if (connect(new_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            close(new_fd);
            continue;
        }
        server_socket = new_fd;
        return 1;
    }
}

int c_wait_server_commands() {
  struct Msg m = default_msg();
  int res;

  while (1) {
    if (command_line.schedule_time > 0) {
        time_t left = command_line.schedule_time - 1 - get_monotonic_sec();
        if (left > 0) sleep((unsigned int)left);
    }
    res = recv_msg(server_socket, &m);
    if (res <= 0) {
      /* Socket error — reconnect and claim job */
      reconnect_to_server();
      struct Msg r = default_msg();
      r.type = RECONNECT;
      r.jobid = command_line.jobid;
      r.u.reconnect.pid = 0;
      send_msg(server_socket, &r);
      res = recv_msg(server_socket, &m);
      if (res == sizeof(m) && m.type == RECONNECT_OK) continue;
      if (res == sizeof(m) && m.type == ERROR_INFO) {
        /* The server no longer knows this job (already finished or removed).
         * There is nothing to run locally, so stop reconnecting forever. */
        warning("The server no longer has job %i; giving up",
                command_line.jobid);
        return EXITCODE_UNKNOWN_ERROR;
      }
      /* Reconnect failed, try again */
      continue;
    }
    if (res != sizeof(m))
      error("Error in wait_server_commands");
    if (m.type == RUNJOB) {
      struct Result result = default_result();
      result.skipped = 0;

      /* The server may ship --setenv variables with the job. The command is
       * executed here, so merge them into our environment before forking. */
      if (m.u.runjob.env_size > 0) {
        char *env = (char *)malloc(m.u.runjob.env_size + 1);
        if (env == NULL) {
          error("Cannot allocate %i bytes for the job environment",
                m.u.runjob.env_size);
        }
        if (recv_bytes(server_socket, env, m.u.runjob.env_size)
            != m.u.runjob.env_size) {
          /* Skipping the data would desynchronise the stream: bail out. */
          error("Error receiving the job environment from the server");
        }
        env[m.u.runjob.env_size] = '\0';
        apply_server_env(env);
        free(env);
      }

      /* These will send RUNJOB_OK */
      if (command_line.depend_on_size && command_line.require_elevel &&
          m.u.runjob.last_errorlevel != 0) {
        result.errorlevel = -1;
        result.user_sec = 0;
        result.system_sec = 0;
        result.real_sec = 0;
        result.skipped = 1;
        c_send_runjob_ok(0, -1);
      } else {
        run_job(m.jobid, &result);
      }
      c_end_of_job(&result);

      /* Try to receive ENDJOB_OK — if server crashed, reconnect */
      res = recv_msg(server_socket, &m);
      {
        int got_endjob_ok = (res == sizeof(m) && m.type == ENDJOB_OK);

        if (!got_endjob_ok) {
          while (1) {
              reconnect_to_server();

              struct Msg r = default_msg();
              r.type = RECONNECT;
              r.jobid = command_line.jobid;
              r.u.reconnect.pid = command_line.rt_pid;
              send_msg(server_socket, &r);

              res = recv_msg(server_socket, &m);
              if (res != sizeof(m)) continue;
              if (m.type == ERROR_INFO) {
                  /* Job already finished server-side (e.g. cleaned up by the
                   * dead-PID reaper). Keep the real local result instead of
                   * reconnecting in a storm. */
                  warning("Server reports job %i already finished; using "
                          "the local result", command_line.jobid);
                  break;
              }
              if (m.type != RECONNECT_OK) continue;

              c_end_of_job(&result);
              res = recv_msg(server_socket, &m);
              if (res == sizeof(m) && m.type == ENDJOB_OK) {
                  got_endjob_ok = 1;
                  break;
              }
              if (res == sizeof(m) && m.type == ERROR_INFO)
                  break;
          }
        }

        /* Store timing info only from a real ENDJOB_OK — never from
         * ERROR_INFO, whose union contents are unrelated. */
        if (got_endjob_ok) {
          command_line.rt_real_sec = m.u.finish_info.real_sec;
          command_line.rt_user_sec = m.u.finish_info.user_sec;
          command_line.rt_system_sec = m.u.finish_info.system_sec;
          command_line.rt_pause_duration = m.u.finish_info.pause_duration;
          command_line.rt_start_time = m.u.finish_info.start_time;
          command_line.rt_enqueue_time = m.u.finish_info.enqueue_time;
          command_line.rt_end_time = m.u.finish_info.end_time;
          command_line.rt_num_slots = m.u.finish_info.num_slots;
        }
      }

      /* Run per-job on-finish callback (user context) */
      /* Run per-job on-finish callback (as user, not root) */
      if (command_line.on_finish_cmd) {
          run_on_finish(command_line.on_finish_cmd, command_line.jobid,
                        command_line.rt_output, result.errorlevel,
                        command_line.rt_pid,
                        command_line.label, command_line.linux_cmd,
                        command_line.rt_real_sec, command_line.rt_user_sec,
                        command_line.rt_system_sec,
                        command_line.rt_pause_duration,
                        command_line.rt_start_time,
                        command_line.rt_enqueue_time,
                        command_line.rt_end_time,
                        command_line.rt_num_slots);
      }
      if (command_line.rt_output) {
          free(command_line.rt_output);
          command_line.rt_output = NULL;
      }
      return result.errorlevel;
    }
  }
  return -1;
}

// check weather the return is line message with a specific header [pre_str].
static int wait_server_lines_and_check(const char *pre_str) {
  struct Msg m = default_msg();
  int res;
  int error_sig = 0;
  while (1) {
    res = recv_msg(server_socket, &m);
    if (res == -1)
      error("Error in wait_server_lines");

    if (res == 0)
      break;
    if (res != sizeof(m))
      // printf("Error in wait_server_lines 2");
      // break;
      error("Error in wait_server_lines 2");
    if (m.type == LIST_LINE) {
      char *buffer;
      buffer = (char *)malloc(m.u.size);
      recv_bytes(server_socket, buffer, m.u.size);
      if (strncmp(buffer, pre_str, strlen(pre_str)) == 0) {
        error_sig++;
      }
      printf("%s", buffer);
      free(buffer);
    }
  }
  return error_sig;
}

void c_wait_server_lines() { wait_server_lines_and_check(""); }

void c_list_jobs() {
  struct Msg m = default_msg();

  m.type = LIST;
  m.u.list.list_format = command_line.list_format;
  m.u.list.term_width = term_width;
#ifdef LT_GPU
  m.u.list.gpu_detail = command_line.gpu_detail;
#endif
  m.jobid = command_line.jobid;
  fill_auth(&m); /* only an explicit --work-tree filters the list */
  send_msg(server_socket, &m);
}

void c_list_jobs_all() {
  struct Msg m = default_msg();

  m.type = LIST_ALL;
  m.u.list.list_format = command_line.list_format;
  m.u.list.term_width = term_width;
#ifdef LT_GPU
  m.u.list.gpu_detail = command_line.gpu_detail;
#endif
  fill_auth(&m);
  // m.u.list.plain_list = command_line.plain_list;
  send_msg(server_socket, &m);
}

/* Exits if wrong */
void c_check_version() {
  struct Msg m = default_msg();
  int res;

  m.type = GET_VERSION;
  /* Double send, so an old local-tasker will answer for sure at least once */
  send_msg(server_socket, &m);
  send_msg(server_socket, &m);

  /* Set up a 2 second timeout to receive the
  version msg. */

  res = recv_msg(server_socket, &m);
  if (res == -1)
    error("Error calling recv_msg in c_check_version");
  if (m.type != VERSION || m.u.version != PROTOCOL_VERSION) {
    error("Wrong server version. Received %i, expecting %i", m.u.version,
          PROTOCOL_VERSION);
  }

  /* Receive also the 2nd send_msg if we got the right version */
  res = recv_msg(server_socket, &m);
  if (res == -1)
    error("Error calling the 2nd recv_msg in c_check_version");
}

/* Read the INFO response stream until the server closes the connection.
 * Any STATE_CHANGED notification that was queued on a --wait-time connection
 * before the INFO request is simply skipped: the INFO payload is the
 * authoritative task state. */
static void c_read_info_response(void) {
  struct Msg m = default_msg();
  int res;

  while (1) {
    res = recv_msg(server_socket, &m);
    if (res == -1)
      error("Error in wait_server_lines");

    if (res == 0)
      break;

    if (res != sizeof(m))
      error("Error in wait_server_lines 2");
    if (m.type == LIST_LINE) {
      char *buffer;
      buffer = (char *)malloc(m.u.size);
      recv_bytes(server_socket, buffer, m.u.size);
      printf("%s", buffer);
      free(buffer);
    }
    if (m.type == INFO_DATA) {
      char *buffer;
      enum { DSIZE = 1000 };

      /* We're going to output data using the stdout fd */
      fflush(stdout);
      buffer = (char *)malloc(DSIZE);
      do {
        res = recv(server_socket, buffer, DSIZE, 0);
        if (res > 0)
          write(1, buffer, res);
      } while (res > 0);
      free(buffer);
      /* The old client-side "Memory: RSS / VIRT" line was removed: RSS is
       * now part of the whole-job resource block and VIRT is printed there
       * too, so reading /proc again would duplicate the same numbers. */
    }
  }
}

void c_show_info() {
  struct Msg m = default_msg();

  m.type = INFO;
  m.jobid = command_line.jobid;

  send_msg(server_socket, &m);
  c_read_info_response();
}

static int64_t monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* --wait-time: register for state notifications on the current connection,
 * wait until the job reaches a terminal state or wait_time seconds elapse,
 * then fetch and print the same detailed info as `-i JOBID` over that same
 * connection. Returns 1 if the job does not exist, 0 otherwise. */
int c_wait_time_show_info(int jobid, int64_t wait_time) {
  struct Msg m = default_msg();
  int64_t deadline;
  int res;
  int state;

  deadline = monotonic_ms() + wait_time * 1000;
  if (deadline < monotonic_ms())
    deadline = INT64_MAX;

  m.type = WAIT_STATE;
  m.jobid = jobid;
  send_msg(server_socket, &m);

  /* The server always sends the current state immediately in reply. */
  res = recv_msg(server_socket, &m);
  if (res == -1 || res == 0 || res != (int)sizeof(m))
    error("Error waiting for the server");
  if (m.type != STATE_CHANGED)
    error("Error waiting for the server (unexpected message %i)", m.type);
  state = (int)m.u.state_info.state;
  if (state < 0) {
    printf("Error: job %i does not exist.\n", jobid);
    return 1;
  }

  while (state != FINISHED && state != SKIPPED) {
    int64_t remain = deadline - monotonic_ms();
    fd_set rfds;
    struct timeval tv;
    int selres;

    if (remain <= 0)
      break;
    FD_ZERO(&rfds);
    FD_SET(server_socket, &rfds);
    tv.tv_sec = (time_t)(remain / 1000);
    tv.tv_usec = (suseconds_t)((remain % 1000) * 1000);
    selres = select(server_socket + 1, &rfds, NULL, NULL, &tv);
    if (selres < 0) {
      if (errno == EINTR)
        continue;
      error("Error in select while waiting for job %i", jobid);
    }
    if (selres == 0)
      break; /* wait-time elapsed; job keeps running */
    res = recv_msg(server_socket, &m);
    if (res == -1 || res == 0 || res != (int)sizeof(m))
      error("Error waiting for the server");
    if (m.type != STATE_CHANGED)
      continue;
    state = (int)m.u.state_info.state;
    if (state < 0) {
      printf("Error: job %i does not exist.\n", jobid);
      return 1;
    }
  }

  /* Reuse the server's existing -i detail path on the same connection. */
  m = default_msg();
  m.type = INFO;
  m.jobid = jobid;
  send_msg(server_socket, &m);
  c_read_info_response();
  return 0;
}

void c_refresh_user() {
  struct Msg m = default_msg();
  m.type = REFRESH_USERS;
  send_msg(server_socket, &m);
}

int c_lock_server() {
  struct Msg m = default_msg();
  m.type = LOCK_SERVER;
  send_msg(server_socket, &m);
  int error_sig = wait_server_lines_and_check("Error:");
  return error_sig;
}

int c_unlock_server() {
  struct Msg m = default_msg();
  m.type = UNLOCK_SERVER;
  send_msg(server_socket, &m);
  int error_sig = wait_server_lines_and_check("Error:");
  return error_sig;
}

void c_suspend_user(int uid) {
  struct Msg m = default_msg();
  // int res;
  m.type = SUSPEND_USER;
  m.jobid = uid;
  fill_auth(&m);
  send_msg(server_socket, &m);
}

void c_resume_user(int uid) {
  struct Msg m = default_msg();
  // int res;
  m.type = RESUME_USER;
  m.jobid = uid;
  fill_auth(&m);
  send_msg(server_socket, &m);
}

void c_show_last_id() {
  struct Msg m = default_msg();
  int res;

  m.type = LAST_ID;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in get_output_file");

  switch (m.type) {
  case LAST_ID:
    printf("%d\n", m.jobid);
  default:
    warning("Wrong internal message in get_output_file line size");
  }
}

void c_send_runjob_ok(const char *ofname, pid_t pid) {
  struct Msg m = default_msg();

  /* Prepare the message */
  m.type = RUNJOB_OK;
  if (ofname) /* ofname == 0, skipped execution */
    m.u.output.store_output = command_line.store_output;
  else
    m.u.output.store_output = 0;
  m.u.output.pid = pid;
  if (m.u.output.store_output)
    m.u.output.ofilename_size = strlen(ofname) + 1;
  else
    m.u.output.ofilename_size = 0;

  send_msg(server_socket, &m);

  /* Send the filename */
  if (m.u.output.store_output)
    send_bytes(server_socket, ofname, m.u.output.ofilename_size);
}

static void c_end_of_job(const struct Result *res) {
  struct Msg m = default_msg();

  m.type = ENDJOB;
  m.u.result = *res; /* struct copy */

  send_msg(server_socket, &m);
}

void c_shutdown_server() {

  struct Msg m = default_msg();
  if (client_uid != 0) {
    printf("Only the root can shutdown the local-tasker server\n");
    return;
  }
  char buf[10];
  printf("Do you want to kill the local-tasker server? (Yes/no) ");
  scanf("%3s", buf);
  if (strcmp(buf, "Yes") != 0) {
    return;
  } else {
    printf("Kill the server!\n");
  }

  m.type = KILL_SERVER;
  send_msg(server_socket, &m);
}

void c_clear_finished() {
  struct Msg m = default_msg();
  if (client_uid == 0) {
    char buf[10];
    printf("Do you want to clear all the finished jobs on the local-tasker "
           "server? (Yes/no) ");
    scanf("%3s", buf);
    if (strcmp(buf, "Yes") != 0) {
      return;
    } else {
      printf("Clear the finished!\n");
    }
  }
  m.type = CLEAR_FINISHED;
  fill_auth(&m);

  send_msg(server_socket, &m);
}

void c_clear_finished_jobs() {
  struct Msg m = default_msg();
  struct Msg reply = default_msg();
  int res;
  int clear_tagged = (client_uid == 0) ? 1 : 0;

  /* Phase 1: ask the server for the counts in this caller's scope. */
  m.type = CLEAR_FINISHED_JOBS;
  fill_auth(&m);
  m.u.clear_finished_jobs.confirm = 0;
  m.u.clear_finished_jobs.clear_tagged = 0;
  send_msg(server_socket, &m);

  res = recv_msg(server_socket, &reply);
  if (res != (int)sizeof(reply)
      || reply.type != ANSWER_CLEAR_FINISHED_JOBS)
    error("Error in clear_finished_jobs preview");

  /* A normal user is asked before work-tree tagged finished jobs are touched;
   * root clears everything directly. Untagged jobs are deleted either way. */
  if (client_uid != 0 && reply.u.clear_finished_jobs.tagged > 0) {
    char line[64];
    printf("There are %d work-tree tagged finished job(s) in your finished "
           "jobs. Clear them? (yes/no) ",
           reply.u.clear_finished_jobs.tagged);
    fflush(stdout);
    if (fgets(line, sizeof(line), stdin) != NULL) {
      char *p = line;
      while (*p == ' ' || *p == '\t') p++;
      for (char *q = p; *q; q++)
        if (*q == '\n' || *q == '\r') { *q = '\0'; break; }
      if (strcasecmp(p, "yes") == 0 || strcasecmp(p, "y") == 0)
        clear_tagged = 1;
    }
  }

  /* Phase 2: confirmed deletion. */
  m = default_msg();
  m.type = CLEAR_FINISHED_JOBS;
  fill_auth(&m);
  m.u.clear_finished_jobs.confirm = 1;
  m.u.clear_finished_jobs.clear_tagged = clear_tagged;
  send_msg(server_socket, &m);

  res = recv_msg(server_socket, &reply);
  if (res != (int)sizeof(reply)
      || reply.type != ANSWER_CLEAR_FINISHED_JOBS)
    error("Error in clear_finished_jobs");

  printf("Cleared %d finished job(s).\n",
         reply.u.clear_finished_jobs.cleared);
}

static char *get_output_file(pid_t *pid, int for_kill) {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request. `for_kill` makes the server apply the work-tree
   * permission check; plain reads keep the historical behaviour. */
  m.type = ASK_OUTPUT;
  m.jobid = command_line.jobid;
  fill_auth(&m);
  m.auth.for_kill = for_kill;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in get_output_file");
  switch (m.type) {
  case ANSWER_OUTPUT:
    if (m.u.output.store_output) {
      /* Receive the output file name */
      string = 0;
      if (m.u.output.ofilename_size > 0) {
        string = (char *)malloc(m.u.output.ofilename_size);
        recv_bytes(server_socket, string, m.u.output.ofilename_size);
      }
      *pid = m.u.output.pid;
      return string;
    }
    *pid = m.u.output.pid;
    return 0;
    /* WILL NOT GO FURTHER */
  case LIST_LINE: /* Only ONE line accepted */
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size) {
      error("Error in get_output_file line size");
    }
    error("Error: in the request: %s", string);
    /* WILL NOT GO FURTHER */
  default:
    warning("Wrong internal message in get_output_file line size");
  }
  /* This will never be reached */
  return 0;
}

void c_hold_job(int jobid) {
  /* This will exit if there is any error */

  // printf("kill the pid: %d\n", pid);
  /* Send SIGTERM to the process group, as pid is for process group */
  // kill(-pid, SIGSTOP);

  struct Msg m = default_msg();
  m.type = HOLD_JOB;
  m.jobid = jobid;
  fill_auth(&m);
  send_msg(server_socket, &m);
  c_wait_server_lines();
}

void c_cont_job(int jobid) {
  // printf("kill the pid: %d\n", pid);
  /* Send SIGTERM to the process group, as pid is for process group */
  // kill(-pid, SIGCONT);

  struct Msg m = default_msg();
  m.type = CONT_JOB;
  m.jobid = jobid;
  fill_auth(&m);
  send_msg(server_socket, &m);
  // not error, restart job
  if (wait_server_lines_and_check("Error") == 0) {
    c_wait_server_lines();
  }

}


int c_requeue_job(int jobid) {
  struct Msg m = default_msg();
  /* The server answers with a LIST_LINE in both cases: a success line
   * ("Job [N] requeued") or an error line starting with "Error:". */
  m.type = REQUEUE_JOB;
  m.jobid = jobid;
  fill_auth(&m);
  send_msg(server_socket, &m);
  return wait_server_lines_and_check("Error") ? 1 : 0;
}


int c_tail() {
  char *str;
  pid_t pid;
  str = get_output_file(&pid, 0);
  if (str == 0) {
    error("Error: the output is not stored. Cannot tail.\n");
  }

  c_wait_running_job_send();

  return tail_file(str, 10 /* Last lines to show */);
}

int c_cat() {
  char *str;
  pid_t pid;
  str = get_output_file(&pid, 0);
  if (str == 0) {
    error("Error: the output is not stored. Cannot cat.\n");
  }
  c_wait_running_job_send();

  return tail_file(str, -1 /* All the lines */);
}

void c_show_output_file() {
  char *str;
  pid_t pid;
  /* This will exit if there is any error */
  str = get_output_file(&pid, 0);
  if (str == 0) {
    error("Error: the output is not stored.\n");
  }
  printf("%s\n", str);
  free(str);
}

void c_show_pid() {
  pid_t pid;
  /* This will exit if there is any error */
  get_output_file(&pid, 0);
  printf("%i\n", pid);
}

int c_find_pid(pid_t pid, int deep_search) {
  struct Msg m = default_msg();
  int res;

  m.type = FIND_PID;
  m.u.find_pid.pid = pid;
  m.u.find_pid.deep = deep_search;
  send_msg(server_socket, &m);

  res = recv_msg(server_socket, &m);
  if (res != sizeof(m)) {
    error("Error in c_find_pid");
  }

  if (m.type == FIND_PID_RESULT) {
    return m.jobid;
  }

  error("Wrong message type in c_find_pid: %i", m.type);
  return -1;
}

void c_kill_job() {
  pid_t pid = 0;
  /* This will exit if there is any error */
  get_output_file(&pid, 1);

  if (pid == -1 || pid == 0) {
    error("Error: strange PID received: %i\n", pid);
  }

  printf("kill the pid: %d\n", pid);
  /* Send SIGTERM to the process group, as pid is for process group */
  kill(-pid, SIGTERM);
}

void c_kill_all_jobs() {
  struct Msg m = default_msg();
  int res;
  char buf[10];
  if (client_uid == 0) {
    printf("Do you want to kill all jobs in [Root]? (Yes/n) ");
  } else {
    printf("Do you want to kill all jobs by this user? (Yes/n) ");
  }

  scanf("%3s", buf);
  if (strcmp(buf, "Yes") != 0) {
    return;
  } else {
    printf("Kill all jobs!\n");
  }
  /* Send the request */
  m.type = KILL_ALL;
  fill_auth(&m);
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in kill_all");
  switch (m.type) {
  case COUNT_RUNNING:
    for (int i = 0; i < m.u.count_running; ++i) {
      int pid;
      res = recv(server_socket, &pid, sizeof(int), 0);
      if (res != sizeof(int))
        error("Error in receiving PID kill_all");
      kill(-pid, SIGTERM);
    }
    return;
  default:
    warning("Wrong internal message in kill_all");
  }
}

void c_remove_job() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request */
  m.type = REMOVEJOB;
  m.jobid = command_line.jobid;
  fill_auth(&m);

  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in remove_job");
  switch (m.type) {
  case REMOVEJOB_OK:
    return;
    /* WILL NOT GO FURTHER */
  case REMOVEJOB_NOK: {
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (strncmp(string, "Running job", 11) == 0) {
      printf("%s", string);
      free(string);
      c_kill_job();
      return;
    }
    fprintf(stderr, "Error: %s", string);
    free(string);
    exit(EXIT_FAILURE);
  }
  default:
    warning("Wrong internal message in remove_job");
  }
  /* This will never be reached */
}

int c_wait_job_recv() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in wait_job");
  switch (m.type) {
  case WAITJOB_OK:
    return m.u.result.errorlevel;
    /* WILL NOT GO FURTHER */
  case LIST_LINE: /* Only ONE line accepted */
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size)
      error("Error in wait_job - line size");
    error("Error: in the request: %s", string);
    /* WILL NOT GO FURTHER */
  default:
    warning("Wrong internal message in c_wait_job");
  }
  /* This will never be reached */
  return -1;
}

static void c_wait_job_send() {
  struct Msg m = default_msg();

  /* Send the request */
  m.type = WAITJOB;
  m.jobid = command_line.jobid;
  send_msg(server_socket, &m);
}

static void c_wait_running_job_send() {
  struct Msg m = default_msg();

  /* Send the request */
  m.type = WAIT_RUNNING_JOB;
  m.jobid = command_line.jobid;
  send_msg(server_socket, &m);
}

/* Returns the errorlevel */
int c_wait_job() {
  c_wait_job_send();
  return c_wait_job_recv();
}

/* Returns the errorlevel */
int c_wait_running_job() {
  c_wait_running_job_send();
  return c_wait_job_recv();
}

void c_send_max_slots(int max_slots) {
  struct Msg m = default_msg();
  /* Send the request */
  m.type = SET_MAX_SLOTS;
  m.u.max_slots = command_line.max_slots;
  send_msg(server_socket, &m);
}

void c_get_max_slots() {
  struct Msg m = default_msg();
  int res;

  /* Send the request */
  m.type = GET_MAX_SLOTS;
  m.u.max_slots = command_line.max_slots;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in move_urgent");
  switch (m.type) {
  case GET_MAX_SLOTS_OK:
    printf("Max slots: %i\n", m.u.max_slots);
    return;
  default:
    warning("Wrong internal message in get_max_slots");
  }
}

void c_move_urgent() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request */
  m.type = URGENT;
  m.jobid = command_line.jobid;
  fill_auth(&m);
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in move_urgent");
  switch (m.type) {
  case URGENT_OK:
    return;
    /* WILL NOT GO FURTHER */
  case LIST_LINE: /* Only ONE line accepted */
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size)
      error("Error in move_urgent - line size");
    error("Error: in the request: %s", string);
    /* WILL NOT GO FURTHER */
  default:
    warning("Wrong internal message in move_urgent");
  }
  /* This will never be reached */
  return;
}

void c_get_state() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request */
  m.type = GET_STATE;
  m.jobid = command_line.jobid;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in get_state - line size");
  switch (m.type) {
  case ANSWER_STATE: {
    /* Single value, not a column: don't leak the -l padding ("running "). */
    const char *st = jstate2string_user_ex(m.u.state_info.state,
                                           m.u.state_info.failed);
    size_t n = strlen(st);
    while (n > 0 && st[n - 1] == ' ')
      n--;
    printf("%.*s\n", (int)n, st);
    return;
  }
    /* WILL NOT GO FURTHER */
  case LIST_LINE: /* Only ONE line accepted */
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size)
      error("Error in get_state - line size");
    error("Error: in the request: %s", string);
    /* WILL NOT GO FURTHER */
  default:
    warning("Wrong internal message in get_state");
  }
  /* This will never be reached */
  return;
}

void c_swap_jobs() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request */
  m.type = SWAP_JOBS;
  m.u.swap.jobid1 = command_line.jobid;
  m.u.swap.jobid2 = command_line.jobid2;
  fill_auth(&m);
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in swap_jobs");
  switch (m.type) {
  case SWAP_JOBS_OK:
    return;
    /* WILL NOT GO FURTHER */
  case LIST_LINE: /* Only ONE line accepted */
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size)
      error("Error in swap_jobs - line size");
    error("Error: in the request: %s", string);
    /* WILL NOT GO FURTHER */
  default:
    warning("Wrong internal message in swap_jobs");
  }
  /* This will never be reached */
  return;
}

void c_get_count_running() {
  struct Msg m = default_msg();
  int res;

  /* Send the request */
  m.type = COUNT_RUNNING;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in count_running - line size");

  switch (m.type) {
  case COUNT_RUNNING:
    printf("%i\n", m.u.count_running);
    return;
  default:
    warning("Wrong internal message in count_running");
  }

  /* This will never be reached */
  return;
}

void c_show_label() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request */
  m.type = GET_LABEL;
  m.jobid = command_line.jobid;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in get_label");

  switch (m.type) {
  case LIST_LINE:
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size)
      error("Error in get_label - line size");

    printf("%s", string);
    free(string);
    return;
  default:
    warning("Wrong internal message in get_label");
  }

  /* This will never be reached */
  return;
}

void c_add_wtime() {
  struct Msg m = default_msg();
  if (client_uid != 0) {
    error("Error: Only the root can change the job's wall time!\n");
  }
  if (command_line.jobid == 0) {
    error("Error: job ID is not specified. "
          "Use --job [jobid] or -J [jobid].\n");
  }
  int res;
  char *string = 0;

  /* Send the request */
  m.type = ADD_WTIME;
  m.jobid = command_line.jobid;
  m.u.newjob.wall_time = command_line.wall_time;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in get_label");

  switch (m.type) {
  case LIST_LINE:
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size)
      error("Error in c_extend_walltime() - line size");

    printf("%s", string);
    free(string);
    return;
  default:
    warning("Wrong internal message in c_extend_walltime()");
  }

  /* This will never be reached */
  return;


}

int c_show_cmd() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request */
  m.type = GET_CMD;
  m.jobid = command_line.jobid;
  send_msg(server_socket, &m);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in show_cmd");

  switch (m.type) {
  case LIST_LINE:
    string = (char *)malloc(m.u.size);
    res = recv_bytes(server_socket, string, m.u.size);
    if (res != m.u.size)
      error("Error in show_cmd - line size");

    /* The server answers with either the command or an error line starting
     * with "Error:" (GET_CMD has no dedicated error message type). A missing
     * job must not look like success. */
    printf("%s", string);
    res = (strncmp(string, "Error:", 6) == 0) ? 1 : 0;
    free(string);
    return res;
  default:
    warning("Wrong internal message in show_cmd");
  }
  return 1;
}

int c_get_env() {
  struct Msg m = default_msg();
  int res;
  char *string = 0;

  /* Send the request */
  m.type = GET_ENV;
  m.u.size = strlen(command_line.label) + 1;
  send_msg(server_socket, &m);
  send_bytes(server_socket, command_line.label, m.u.size);

  /* Receive the answer */
  res = recv_msg(server_socket, &m);
  if (res != sizeof(m))
    error("Error in get_env");

  switch (m.type) {
  case LIST_LINE:
    if (m.u.size) {
      string = (char *)malloc(m.u.size);
      res = recv_bytes(server_socket, string, m.u.size);
      if (res != m.u.size)
        error("Error in get_env - line size");

      printf("%s\n", string);
      free(string);
      return 0;
    } else {
      /* The server answers with a zero-length payload only when the variable
       * is not set at all (an empty value still sends the 1-byte NUL), so a
       * missing variable can be reported with a non-zero status instead of
       * being indistinguishable from an empty one. */
      printf("\n");
      fprintf(stderr, "Error: environment variable '%s' is not set.\n",
              command_line.label);
      return 1;
    }

  default:
    warning("Wrong internal message in get_env");
  }
  return 1;
}

void c_set_env() {
  struct Msg m = default_msg();

  /* Send the request */
  m.type = SET_ENV;
  m.u.size = strlen(command_line.label) + 1;
  send_msg(server_socket, &m);
  send_bytes(server_socket, command_line.label, m.u.size);
}

void c_unset_env() {
  struct Msg m = default_msg();

  /* Send the request */
  m.type = UNSET_ENV;
  m.u.size = strlen(command_line.label) + 1;
  send_msg(server_socket, &m);
  send_bytes(server_socket, command_line.label, m.u.size);
}

void c_show_credential(void) {
  struct Msg m = default_msg();
  m.type = GET_CREDENTIAL;
  send_msg(server_socket, &m);
}

/* Standalone action: ask the server to remove this job's work-tree tag. */
void c_unlock_job_tag(int jobid) {
  struct Msg m = default_msg();
  m.type = UNLOCK_TAG;
  m.jobid = jobid;
  fill_auth(&m);
  send_msg(server_socket, &m);
}

void c_check_daemon() {
  int res;
  server_socket = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_socket == -1)
    error("getting the server socket");

  create_socket_path(&socket_path);

  res = try_connect(server_socket);

  /* Good connection */
  if (res == 0) {
    printf("Connected to the local-tasker server.\n");
    exit(EXIT_SUCCESS);
  } else {
    error("Error: Failed to connect to the local-tasker server.\n");  }
}
