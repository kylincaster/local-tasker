/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Lightweight resource monitoring.

    CPU time is read from the job's cgroup at the end of the job (and on demand
    for a running job), which covers every process in the job: MPI ranks,
    grandchildren and threads. RSS is sampled at a low frequency (default 5 s,
    configurable with LT_RSS_INTERVAL) from the same cgroup.
*/
#ifndef RESOURCE_H
#define RESOURCE_H

#include "jobs.h"

/* Read the configured sample interval and initialise the module. Call once at
 * server start, after config_load() and the cgroup init. */
void resource_init(void);

/* Periodic RSS sampler, called from the server's one-second loop. It applies
 * the configured interval itself, so calling it every tick is cheap: only due
 * jobs are read. */
void resource_sample_periodic(void);

/* Read the final CPU counters and wall time, before the cgroup is removed.
 * Called from job_finished(). */
void resource_finalize_job(struct Job *p);

/* Build a display/report snapshot. For a running or paused job the live CPU
 * and RSS values are read from the cgroup and merged with the samples already
 * collected; a finished job just returns the stored values. Never modifies p. */
void resource_snapshot(const struct Job *p, struct ResourceStats *out);

/* VmSize of one PID, in KiB. Used only for the informational VIRT line:
 * a cgroup has no virtual-size counter, and a dead PID yields 0. */
int resource_virt_kb(pid_t pid, int64_t *kb);

/* Helpers used by -i and the JSON export. */
double resource_cpu_efficiency(const struct ResourceStats *r);
int64_t resource_rss_avg_kb(const struct ResourceStats *r);
int resource_has_cpu(const struct ResourceStats *r);
int resource_has_rss(const struct ResourceStats *r);

#endif /* RESOURCE_H */
