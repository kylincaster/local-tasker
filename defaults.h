/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Build-time defaults. Override at runtime via environment variables.
    LT_SOCKET, LT_USER_PATH, LT_LOGFILE_PATH, LT_SQLITE_PATH, LT_MAXFINISHED,
    LT_MAX_WALL_TIME, LT_SORTJOBS, LT_SAVELIST, LT_ONFINISH, LT_SERVICE_NAME.
*/
#ifndef DEFAULTS_H
#define DEFAULTS_H

#include <stdlib.h>

#define DEFAULT_BASE_DIR "/home/kylin/Public/local-tasker"
#define DEFAULT_USER_PATH DEFAULT_BASE_DIR "/user.txt"
#define DEFAULT_LOG_PATH DEFAULT_BASE_DIR "/log.txt"
#define DEFAULT_SQLITE_PATH DEFAULT_BASE_DIR "/localtasker.db"
#define DEFAULT_USER_LOCK_TIME 30
#define DEFAULT_ROOT_LOCK_TIME 86400
#define DEFAULT_MAX_WALL_TIME 604800 /* 7 days in seconds */
#define DEFAULT_HPC_NAME "intel_laptop"

/* Service name shown in the job list header and in the help text.
 * A non-empty LT_SERVICE_NAME overrides the build-time default. */
static inline const char *lt_service_name(void) {
    const char *name = getenv("LT_SERVICE_NAME");
    return (name != NULL && name[0] != '\0') ? name : DEFAULT_HPC_NAME;
}

#endif /* DEFAULTS_H */
