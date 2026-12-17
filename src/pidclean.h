/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    MPI PID Cleaner: scans for MPI launchers that match a whitelisted
    executable path and Linux group, verifies via LocalTasker's cgroups
    whether they belong to an active job, and cleans up long-lived orphans
    together with their entire process tree.
*/
#ifndef PIDCLEAN_H
#define PIDCLEAN_H

#include <sys/types.h>

struct LtPidCleanConfig;

#ifdef ENABLE_PID_CLEANER
/* Copy a snapshot of active jobs (id + root pid) for the cleaner thread.
 * Must be called from the main server thread. */
void pidclean_refresh_jobs(void);

/* Create the background thread. Returns 0 when started, -1 on failure or
 * when the configuration leaves the cleaner disabled (empty path). */
int pidclean_start(const struct LtPidCleanConfig *cfg);

/* Wake and join the background thread. Idempotent; safe during shutdown. */
void pidclean_stop(void);

int pidclean_is_active(void);
#endif

#endif /* PIDCLEAN_H */
