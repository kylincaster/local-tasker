/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef CONFIG_H
#define CONFIG_H

#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

#include "worktree.h"
#include "gpu.h"

/* Hard limits: a config value above these is rejected, not clamped, because
 * silently accepting nonsense hides operator mistakes. */
#define MAX_SLOTS_LIMIT 8192
#define MAXCONN_LIMIT 8192
#define USER_LIMIT_NAME_MAX 256
#define CONFIG_PATH_MAX 512
#define CONFIG_SERVICE_NAME_MAX 128
#define PIDCLEAN_MAX_PATHS 64
#define PIDCLEAN_SELECT_MAX 256
#define PIDCLEAN_GROUP_MAX USER_LIMIT_NAME_MAX
#define CONFIG_GPU_MEM_MAX 1024
#define CONFIG_GPU_ID_MAX 256
#define DEFAULT_GPU_MONITOR_INTERVAL 20

/* Effective [global] settings after parsing and validation. */
struct LtGlobalConfig {
  char service_name[CONFIG_SERVICE_NAME_MAX]; /* LT_SERVICE_NAME: required */
  int slots;                 /* LT_SLOTS: system-wide concurrent slot cap */
  int64_t max_wall_time;     /* LT_MAX_WALL_TIME: job wall-time cap (s) */
  int first_jobid;           /* LT_FIRST_JOBID */
  char logfile_path[CONFIG_PATH_MAX];
  char sqlite_path[CONFIG_PATH_MAX];
  int max_finished;          /* LT_MAXFINISHED */
  int max_conn;              /* LT_MAXCONN */
  int rss_interval;          /* LT_RSS_INTERVAL: RSS sampling seconds, 0=off */
};

/* Per-user limits. slots / max_wall_time are -1 until resolved by inheritance.
 * credential is the optional, non-inherited --unlock-tag credential
 * (empty = the auto-generated "user:<name>" fallback). gpu_memory is the raw
 * GPU quota string ("0=8G,1=12G"); it IS inherited from [user:root]. */
struct UserLimit {
  char name[USER_LIMIT_NAME_MAX];
  int slots;
  int64_t max_wall_time;
  char credential[LT_CREDENTIAL_MAX];
  char gpu_memory[CONFIG_GPU_MEM_MAX];
  int has_gpu_memory;
};

/* Optional [GPU.config] section. GPU_ID may be omitted (use all GPUs).
 * policy values: "increase" or "kill"; monitor_interval is seconds. */
struct LtGpuConfig {
  char gpu_id_list[CONFIG_GPU_ID_MAX];
  int has_gpu_id_list;
  int policy;
  int has_policy;
  int monitor_interval;
};

/* Optional [pidclean.mpi] section. path_count == 0 means the MPI PID Cleaner
 * is disabled (no background thread is created), even when compiled in. */
struct LtPidCleanConfig {
  char select[PIDCLEAN_SELECT_MAX];
  int timeout;                /* seconds an unowned process is tolerated */
  char group[PIDCLEAN_GROUP_MAX];
  int path_count;
  char paths[PIDCLEAN_MAX_PATHS][CONFIG_PATH_MAX];
};

/* Load and validate config.ini. `explicit_path` comes from --config; NULL means
 * "config.ini next to the executable". Exits with a message on any error. */
int config_load(const char *explicit_path);

/* Re-read the loaded config file's user sections at runtime. Global settings
 * are never changed. Returns 0 on success; on failure errbuf gets a reason and
 * all previous state is kept. Removing a configured user is rejected. */
int config_reload_users(char *errbuf, size_t errsz);

const struct LtGlobalConfig *config_global(void);
const struct LtPidCleanConfig *config_pidclean(void);
const struct LtGpuConfig *config_gpu(void);

/* [user:root]: root's own limits (uid 0 only). */
const struct UserLimit *config_root_limit(void);

/* Explicitly configured [user:NAME], or NULL. Values already have inheritance
 * and global caps applied. */
const struct UserLimit *config_user_limit(const char *name);

int config_user_limit_count(void);
const struct UserLimit *config_user_limit_at(int i);

const char *config_path(void);

/* Resolve a value from the config relative to the config file's directory. */
const char *config_resolve_path(const char *value);

/* Print the effective configuration (used at startup so a run is reproducible
 * and AI/automated testing can assert on it). */
void config_dump(FILE *out);

#endif /* CONFIG_H */
