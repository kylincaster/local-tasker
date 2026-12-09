/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include "resource.h"
#include "cgroups.h"
#include "config.h"
#include "defaults.h"
#include "runtime_limit.h"
#include <stdio.h>
#include <string.h>

static int rss_interval = DEFAULT_RSS_INTERVAL;

void resource_init(void)
{
    int configured = config_global()->rss_interval;

    /* 0 (or a negative value from a foreign config) disables sampling. The
     * default is applied by config.c when LT_RSS_INTERVAL is omitted. */
    rss_interval = configured > 0 ? configured : 0;
}

void resource_sample_periodic(void)
{
    size_t i, n;
    time_t now;

    if (rss_interval <= 0)
        return;

    now = get_monotonic_sec();
    n = vec_size(&active_jobs);
    for (i = 0; i < n; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        int64_t kb;

        if (p->pid <= 0)
            continue;
        if (p->state != RUNNING && p->state != PAUSE && p->state != ABNORMAL)
            continue;

        /* last_sample == 0 means "not sampled yet": take the first sample on
         * the next tick, then one every rss_interval seconds. */
        if (p->resource.rss_last_sample != 0 &&
            now - p->resource.rss_last_sample < rss_interval)
            continue;

        /* Update the timestamp even when the read fails: a missing cgroup
         * (controller unavailable, job just cleaned up) must not make the
         * sampler retry every second. */
        p->resource.rss_last_sample = now;
        if (cgroups_get_rss_kb(p, &kb)) {
            p->resource.rss_cur_kb = kb;
            if (kb > p->resource.rss_peak_kb)
                p->resource.rss_peak_kb = kb;
            p->resource.rss_sum_kb += kb;
            p->resource.rss_samples++;
            p->resource.rss_valid = 1;
        }
        /* VIRT is not a cgroup counter: sample the main PID's VmSize so a
         * finished job can still show the last observed value. */
        if (resource_virt_kb(p->pid, &kb)) {
            p->resource.virt_kb = kb;
            p->resource.virt_valid = 1;
        }
    }
}

void resource_finalize_job(struct Job *p)
{
    int64_t user_us = 0, sys_us = 0, total_us = 0;
    time_t wall;

    if (p == NULL)
        return;

    /* Use the same wall time the list shows: the client reports real_sec; if
     * it is missing fall back to the server-side start/end timestamps. */
    wall = p->result.real_sec;
    if (wall <= 0)
        wall = p->info.end_time - p->info.start_time;
    if (wall < 0)
        wall = 0;
    p->resource.wall_us = (int64_t)wall * 1000000;

    if (p->pid > 0 &&
        cgroups_get_cpu_usage(p, &user_us, &sys_us, &total_us)) {
        if (total_us <= 0)
            total_us = user_us + sys_us;
        p->resource.cpu_user_us = user_us;
        p->resource.cpu_sys_us = sys_us;
        p->resource.cpu_total_us = total_us;
        p->resource.cpu_valid = 1;
    }
}

void resource_snapshot(const struct Job *p, struct ResourceStats *out)
{
    if (p == NULL || out == NULL)
        return;

    *out = p->resource;
    out->rss_last_sample = 0;

    if (p->pid <= 0)
        return;

    /* A running/paused job has no finalised CPU value yet: read the live
     * cgroup counters. A finished job keeps its finalised values (its cgroup
     * is already gone, so a read would just fail). */
    if (p->state != FINISHED && p->state != SKIPPED) {
        int64_t user_us = 0, sys_us = 0, total_us = 0, kb = 0;
        time_t elapsed = 0;
        if (p->info.start_time > 0)
            elapsed = get_monotonic_sec() - p->info.start_time;
        if (elapsed < 0)
            elapsed = 0;
        out->wall_us = (int64_t)elapsed * 1000000;

        if (cgroups_get_cpu_usage(p, &user_us, &sys_us, &total_us)) {
            if (total_us <= 0)
                total_us = user_us + sys_us;
            out->cpu_user_us = user_us;
            out->cpu_sys_us = sys_us;
            out->cpu_total_us = total_us;
            out->cpu_valid = 1;
        }
        if (cgroups_get_rss_kb(p, &kb)) {
            out->rss_cur_kb = kb;
            if (kb > out->rss_peak_kb)
                out->rss_peak_kb = kb;
            out->rss_valid = 1;
        }
        if (resource_virt_kb(p->pid, &kb)) {
            out->virt_kb = kb;
            out->virt_valid = 1;
        }
    }
}

double resource_cpu_efficiency(const struct ResourceStats *r)
{
    if (r == NULL || r->wall_us <= 0)
        return 0.0;
    /* CPU total may legitimately exceed the wall time (MPI on several cores),
     * so this is deliberately not clamped to 100%. */
    return 100.0 * (double)r->cpu_total_us / (double)r->wall_us;
}

int64_t resource_rss_avg_kb(const struct ResourceStats *r)
{
    if (r == NULL || r->rss_samples <= 0)
        return 0;
    /* Average of the samples actually collected (not a kernel lifetime
     * maximum), exactly as the low-frequency poller observed it. */
    return r->rss_sum_kb / r->rss_samples;
}

int resource_has_cpu(const struct ResourceStats *r)
{
    return r != NULL && r->cpu_valid;
}

int resource_has_rss(const struct ResourceStats *r)
{
    return r != NULL && r->rss_valid;
}

/* Informational only: VmSize of the job's main PID. The cgroup memory
 * controller has no virtual-size counter, and MPI ranks have their own
 * address spaces, so this is deliberately labelled "main PID" in spirit: it
 * is one number, not a whole-job total. */
int resource_virt_kb(pid_t pid, int64_t *kb)
{
    char path[64];
    char line[256];
    FILE *fp;

    if (pid <= 0 || kb == NULL)
        return 0;
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    fp = fopen(path, "r");
    if (fp == NULL)
        return 0;

    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "VmSize:", 7) == 0) {
            long v;
            if (sscanf(line + 7, "%ld", &v) == 1) {
                fclose(fp);
                *kb = (int64_t)v;
                return 1;
            }
            break;
        }
    }
    fclose(fp);
    return 0;
}
