/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Build-time defaults.

    Server configuration (slots, wall-time, log/db paths, per-user limits) lives
    in config.ini, not in the environment — see config.h. The remaining
    environment variables only affect the client or crash handling:
    LT_SOCKET, LT_SERVER_BIN, LT_SERVICE_NAME, LT_SAVELIST, LT_ONFINISH,
    LT_ENV, TMPDIR.
*/
#ifndef DEFAULTS_H
#define DEFAULTS_H

#include <stdlib.h>

/* A debug build is a throwaway non-root test channel: it must never read or
 * write the production database, log or user file. Defaults point into a
 * per-user /tmp directory so `make DEBUG=1 && ./local-tasker-debug ...` works
 * out of the box without touching anything an admin installed. */
#ifdef LT_DEBUG_BUILD
#define DEFAULT_BASE_DIR "/tmp/localtasker-debug"
/* Debug channels start with a generous slot budget so parallel test jobs are
 * not throttled by an artificially small default. */
#define DEFAULT_MAX_SLOTS 32
#else
#define DEFAULT_BASE_DIR "/home/kylin/Public/local-tasker"
#endif
#define DEFAULT_LOG_PATH DEFAULT_BASE_DIR "/log.txt"
#define DEFAULT_SQLITE_PATH DEFAULT_BASE_DIR "/local-tasker.db"
#define DEFAULT_USER_LOCK_TIME 30
#define DEFAULT_ROOT_LOCK_TIME 86400
#define DEFAULT_MAX_WALL_TIME 604800 /* 7 days in seconds */
/* Low-frequency RSS sampling interval (seconds). Configurable with
 * LT_RSS_INTERVAL; 0 disables sampling. */
#define DEFAULT_RSS_INTERVAL 5
#define DEFAULT_HPC_NAME "intel_laptop"

/* Service name shown in the job list header and in the help text.
 * A non-empty LT_SERVICE_NAME overrides the build-time default. */
static inline const char *lt_service_name(void) {
    const char *name = getenv("LT_SERVICE_NAME");
    return (name != NULL && name[0] != '\0') ? name : DEFAULT_HPC_NAME;
}

#endif /* DEFAULTS_H */
