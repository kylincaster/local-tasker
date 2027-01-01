/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef USER_H
#define USER_H

#include <stdint.h>
#include <sys/types.h>
#include "vec.h"
#include "worktree.h"
#include "config.h"
#include "gpu.h"

#define USER_NAME_WIDTH 256
#define USER_MAX 100
#define root_UID 0

struct Job;

struct User {
    char name[USER_NAME_WIDTH];
    uid_t uid;
    int max_slots;
    int64_t max_wall_time;   /* per-user cap; from config [user:X] */
    int busy;
    int jobs;
    int queue;
    int locked;
    /* --unlock-tag credential for this Linux user. Configured in config.ini,
     * or the auto-generated "user:<name>" fallback from
     * work_tree_user_defaults(). */
    char credential[LT_CREDENTIAL_MAX];
#ifdef LT_GPU
    /* Raw gpu_memory quota string inherited/configured for this user. */
    char gpu_memory[CONFIG_GPU_MEM_MAX];
    int has_gpu_memory;
    int64_t gpu_quota[GPU_MAX_DEVICES]; /* resolved limit bytes, -1 = total */
    int64_t gpu_used[GPU_MAX_DEVICES];  /* charged bytes per GPU ID */
#endif
};

extern vec_t users_vec;
extern int server_uid;
extern char *logfile_path;

#define USER(idx) ((struct User *)vec_get(&users_vec, (size_t)(idx)))

const char *get_kill_sh_path(void);
void read_user_file(const char *path);
struct User *find_user_by_uid(uid_t uid);
struct User *get_user_by_pid(pid_t pid);
void c_refresh_user(void);
const char *set_server_logfile(void);
void write_logfile(const struct Job *p);
const char *uid2user_name(int uid);
int read_first_jobid_from_logfile(const char *path);
void kill_pids(int ppid, int signal, const char *cmd);

#endif /* USER_H */
