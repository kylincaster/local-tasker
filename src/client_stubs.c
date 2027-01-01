/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
/* client_stubs.c — 共享代码(error.c/execute.c)引用、但实现属于服务端 .o
 * 的符号，在客户端二进制中的极简替代。include 原头文件保证签名一致。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "main.h"
#include "jobs.h"     /* max_jobs, max_slots, dump_jobs_struct */
#include "cgroups.h"  /* CGROUP_PATTERN, cgroups_freeze_ok */
#include "server.h"   /* dump_conns_struct */
#include "notify.h"   /* dump_notifies_struct */
#include "sqlite.h"   /* close_sqlite */

/* 真身在 jobs.c:43,63；客户端内仅 error_file_banner(error.c:246-248) 读它们，
 * 而 banner 只被服务端调用，客户端内是死代码，值无关紧要。保持同初值。 */
int max_jobs = 0;
int max_slots = 1;

int close_sqlite(void) { return 0; }                  /* 真身 sqlite.c:87 */
void dump_jobs_struct(FILE *out)     { (void)out; }   /* 真身 jobs.c:1874 */
void dump_notifies_struct(FILE *out) { (void)out; }   /* 真身 notify.c:167 */
void dump_conns_struct(FILE *out)    { (void)out; }   /* 真身 server.c:1063 */

/* cgroups.c:832 的客户端镜像：v1 路径(cgroups.c:535-541)与 v2 路径
 * (cgroups.c:391-412) 都探测，三种构建变体下行为一致，无需变体宏。 */
int cgroups_freeze_ok(int jobid, pid_t pid) {
#ifdef LT_DEBUG_BUILD
  /* A debug build creates no cgroups, so nothing will ever appear on disk and
   * execute.c would burn its full 5-minute wait. Report "ready" at once. */
  (void)jobid;
  (void)pid;
  return 1;
#else
  char path[256];
  snprintf(path, sizeof(path),
           LT_CGROUP_ROOT "/freezer/" CGROUP_PATTERN "/freezer.state",
           jobid, (int)pid);
  if (access(path, F_OK) == 0)
    return 1;
  snprintf(path, sizeof(path),
           LT_CGROUP_ROOT "/" CGROUP_PATTERN "/cgroup.procs",
           jobid, (int)pid);
  FILE *fp = fopen(path, "r");
  if (fp == NULL)
    return 0;
  char line[64];
  int found = 0;
  while (fgets(line, sizeof(line), fp))
    if ((pid_t)atoi(line) == pid) { found = 1; break; }
  fclose(fp);
  return found;
#endif
}
