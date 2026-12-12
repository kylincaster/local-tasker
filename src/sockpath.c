/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "main.h"
#include "sockpath.h"

int server_socket;
char *socket_path;
int should_check_owner = 0;

void create_socket_path(char **path) {
  char *tmpdir;
#ifdef LT_DEBUG_BUILD
  /* A debug build gets its own socket name so it can never talk to (or be
   * mistaken for) a production server on socket-lt.root. */
  char userid[20] = "debug";
#else
  char userid[20] = "root";
#endif
  int size;

  /* As a priority, LT_SOCKET mandates over the path creation */
  *path = getenv("LT_SOCKET");
  if (*path != 0) {
    /* We need this in our memory, for forks and future 'free'. */
    size = strlen(*path) + 1;
    *path = (char *)malloc(size);
    if (*path == NULL)
      return;
    strcpy(*path, getenv("LT_SOCKET"));

    /* We don't want to check ownership of the socket here,
     * as the user may have thought of some shared queue */
    should_check_owner = 0;
    return;
  }

  /* ... if the $LT_SOCKET doesn't exist ... */
  /* Create the path */
  tmpdir = getenv("TMPDIR");
  if (tmpdir == NULL)
    tmpdir = "/tmp";

  /* Calculate the size */
  size = strlen(tmpdir) + strlen("/socket-lt.") + strlen(userid) + 1;

  /* Freed after preparing the socket address */
  *path = (char *)malloc(size);
  if (*path == NULL)
    return;

  snprintf(*path, size, "%s/socket-lt.%s", tmpdir, userid);

  should_check_owner = 1;
}

int try_connect(int s) {
  struct sockaddr_un addr;
  int res;

  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, socket_path);

  res = connect(s, (struct sockaddr *)&addr, sizeof(addr));

  return res;
}
