/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <sys/types.h>
#include <sys/socket.h>
#include <stdio.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#include "main.h"
#include "msg.h"
#include "jobs.h"
#include "defaults.h"
#include "msgdump.h"
#include "error.h"

/* 本文件兼承载客户端/服务端共享状态（见文件末尾）。 */

/* Return the number of bytes sent, or -1 on error. */
int send_bytes(const int fd, const char *data, int bytes) {
    int res;
    int offset = 0;

    if (bytes <= 0)
        return 0;

    while (offset < bytes) {
        do {
            res = send(fd, data + offset, bytes - offset, 0);
        } while (res == -1 && errno == EINTR);

        if (res == -1) {
            warning("Sending %i bytes to %i.", bytes, fd);
            return -1;
        }
        if (res == 0)
            break; /* peer is not consuming; do not spin forever */
        offset += res;
    }

    return offset;
}

/* Return the number of bytes received, 0 on clean EOF, or -1 on error. */
int recv_bytes(const int fd, char *data, int bytes) {
    int res;
    int offset = 0;

    if (bytes <= 0)
        return 0;

    while (offset < bytes) {
        do {
            res = recv(fd, data + offset, bytes - offset, 0);
        } while (res == -1 && errno == EINTR);

        if (res == -1) {
            warning("Receiving %i bytes from %i.", bytes, fd);
            return -1;
        }
        /* EOF: return what we already have. Never loop on offset += 0. */
        if (res == 0)
            break;
        offset += res;
    }

    return offset;
}

void send_msg(const int fd, const struct Msg *m) {
    int res;

    if (0)
        msgdump(stderr, m);
    res = send_bytes(fd, (const char *)m, sizeof(*m));
    if (res != (int)sizeof(*m))
        warning_msg(m, "Sending a message to %i, sent %i bytes, should "
                       "send %i.", fd,
                    res, (int)sizeof(*m));
}

int recv_msg(const int fd, struct Msg *m) {
    int res;

    res = recv_bytes(fd, (char *)m, sizeof(*m));
    if (res == -1) {
        warning_msg(m, "Receiving a message from %i.", fd);
        return -1;
    }
    if (res != (int)sizeof(*m)) {
        if (res > 0)
            warning_msg(m, "Receiving a message from %i, received %i bytes, "
                           "should have received %i.", fd,
                        res, (int)sizeof(*m));
        return res;
    }
    if (0)
        msgdump(stderr, m);

    /* ERROR_INFO may or may not carry a message. A zero-sized one (as sent by
     * RECONNECT for an already-finished job) is returned to the caller so the
     * client can handle it instead of dying/looping. */
    if (m->type == ERROR_INFO && m->u.size > 0) {
        char *buf = (char *)malloc((size_t)m->u.size + 1);
        if (buf == NULL) {
            warning_msg(m, "Receiving an error message from %i: out of memory",
                        fd);
            return -1;
        }
        res = recv_bytes(fd, buf, m->u.size);
        if (res != m->u.size) {
            warning_msg(m, "Receiving an error message from %i.", fd);
            free(buf);
            return -1;
        }
        buf[m->u.size] = '\0';
        error("ERROR: %s", buf);
    }
    return res;
}

void send_ints(const int fd, const int* data, int num) {
    if (send_bytes(fd, (const char *)&num, sizeof(int)) != (int)sizeof(int)) {
        warning("Sending the number of ints to %i.", fd);
        return;
    }

    if (num > 0) {
        if (send_bytes(fd, (const char *)data, num * sizeof(int))
            != num * (int)sizeof(int))
            warning("Sending %i bytes to %i.", num * (int)sizeof(int), fd);
    }
}

/* Reads a length-prefixed int array. Returns NULL on short read/EOF and sets
 * *num to 0 so the caller can tell the difference between "empty" and
 * "truncated". Never asserts: a disappearing client must not abort the
 * server. */
int *recv_ints(const int fd, int *num) {
    int count = 0;
    int *data = 0;
    int expected;

    *num = 0;
    if (recv_bytes(fd, (char *)&count, sizeof(int)) != (int)sizeof(int)) {
        warning("Receiving the number of ints from %i.", fd);
        return NULL;
    }
    if (count <= 0)
        return NULL;
    /* Sanity cap: the count comes from the wire. */
    if (count > 1024 * 1024) {
        warning("Refusing an unreasonable int count from %i (%i).", fd, count);
        return NULL;
    }

    expected = count * (int)sizeof(int);
    data = (int *)malloc((size_t)expected);
    if (data == 0)
        return NULL;

    if (recv_bytes(fd, (char *)data, expected) != expected) {
        warning("Receiving %i bytes from %i.", expected, fd);
        free(data);
        return NULL;
    }

    *num = count;
    return data;
}

char const *jstate2string(enum Jobstate s) {
    char const *jobstate;
    switch (s) {
    case QUEUED:         jobstate = "queued  "; break;
    case RUNNING:        jobstate = "running "; break;
    case FINISHED:       jobstate = "finished"; break;
    case SKIPPED:
    case HOLDING_CLIENT: jobstate = "skipped "; break;

    case WAIT:           jobstate = "wait    "; break;
    case DELINK:         jobstate = "delink  "; break;
    case LOCKED:         jobstate = "locked  "; break;
    case ABNORMAL:       jobstate = "abnormal"; break;
    case PAUSE:          jobstate = "pause   "; break;
    default:             jobstate = "UNKNOWN ";
    }
    return jobstate;
}

const char *jstate2string_user_ex(enum Jobstate state, int failed) {
    if (state == FINISHED && failed)
        return "failed";
    return jstate2string(state);
}

/* ---- 客户端/服务端共享状态 ---- */

struct CommandLine command_line;
/* 80 is the non-TTY default; get_terminal_width() overrides it, and the server
 * clamps whatever a client sends (see server.c LIST/LIST_ALL). */
int term_width = 80;

void default_command_line(void) {
  command_line.request = c_LIST;
  command_line.hub_action = HUB_NONE;
  command_line.need_server = 0;
  command_line.store_output = 1;
  command_line.should_go_background = 1;
  command_line.should_keep_finished = 1;
  command_line.gzip = 0;
  command_line.stderr_apart = 0;
  command_line.linux_cmd = NULL;
  command_line.label = NULL;
  command_line.work_tree = NULL;
  command_line.unlock_tag = 0;
  command_line.unlock_credential = NULL;
  command_line.depend_on_size = 0;
  command_line.depend_on = NULL; /* -1 means depend on previous */
  command_line.max_slots = 1;
  command_line.reset_slots = 0;
  command_line.wait_enqueuing = 1;
  command_line.num_slots = 1;
  command_line.require_elevel = 0;
  command_line.logfile = NULL;
  command_line.on_finish_cmd = getenv("LT_ONFINISH");
  command_line.rt_pid = 0;
  command_line.rt_output = NULL;
  command_line.rt_real_sec = 0;
  command_line.rt_user_sec = 0;
  command_line.rt_system_sec = 0;
  command_line.rt_pause_duration = 0;
  command_line.taskpid = 0;
  command_line.n_retry = 0;
  command_line.start_time = 0;
  command_line.wall_time = DEFAULT_MAX_WALL_TIME; // in hours
  command_line.schedule_time = 0;
  command_line.wait_time = 0;
  command_line.has_wait_time = 0;
  command_line.jobid = 0;
  command_line.list_format = DEFAULT;
  command_line.only_daemon = 0;
  command_line.start_service = 0;
}

struct Msg default_msg() {
  struct Msg m;
  memset(&m, 0, sizeof(struct Msg));
  return m;
}

struct Result default_result() {
  struct Result result;
  memset(&result, 0, sizeof(struct Result));
  return result;
}
