/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef SERVER_H
#define SERVER_H

#include <stdint.h>
#include "msg.h"

struct ucred {
  uint32_t pid;
  uint32_t uid;
  uint32_t gid;
};

struct User;

struct Client_conn {
  int socket;
  int hasjob;
  int jobid;
  struct User *user;
};

enum { MAXCONN = 1000 };

extern char *logdir;

/* server.c */
void server_main(int notify_fd, char *_path);
void dump_conns_struct(FILE *out);
/* 1 if a connected client is still responsible for this job (it will send
 * ENDJOB or be cleaned up on disconnect). Used to keep the dead-PID reaper
 * from stealing jobs that a client is still waiting on. */
int server_has_client_for_job(int jobid);

#endif /* SERVER_H */
