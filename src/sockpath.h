/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef SOCKPATH_H
#define SOCKPATH_H

extern char *socket_path;      /* 由 create_socket_path 分配 */
extern int should_check_owner; /* 服务端 try_check_ownership 读取 */
extern int server_socket;      /* 定义在 sockpath.c，声明兼见于 main.h:114 */
void create_socket_path(char **path);
int try_connect(int s);

#endif /* SOCKPATH_H */
