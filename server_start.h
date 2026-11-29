/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef SERVER_START_H
#define SERVER_START_H

void wait_server_up(int fd);
int ensure_server_up(int daemonFlag);
void notify_parent(int fd);
int ensure_single_instance_kill(int grace_seconds);

#endif /* SERVER_START_H */
