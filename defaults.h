/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Build-time defaults. Override at runtime via environment variables.
    LT_SOCKET, LT_USER_PATH, LT_LOGFILE_PATH, LT_SQLITE_PATH, LT_MAXFINISHED,
    LT_MAX_WALL_TIME, LT_SORTJOBS, LT_SAVELIST, LT_ONFINISH.
*/
#ifndef DEFAULTS_H
#define DEFAULTS_H

#define DEFAULT_BASE_DIR "/home/kylin/Public/task-spooler"
#define DEFAULT_USER_PATH DEFAULT_BASE_DIR "/user.txt"
#define DEFAULT_LOG_PATH DEFAULT_BASE_DIR "/log.txt"
#define DEFAULT_SQLITE_PATH DEFAULT_BASE_DIR "/localtasker.db"
#define DEFAULT_USER_LOCK_TIME 30
#define DEFAULT_ROOT_LOCK_TIME 86400
#define DEFAULT_MAX_WALL_TIME 604800 /* 7 days in seconds */
#define DEFAULT_HPC_NAME "intel_laptop"

#endif /* DEFAULTS_H */
