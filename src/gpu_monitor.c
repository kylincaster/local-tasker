/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Asynchronous GPU memory monitor thread. The thread only collects process
    memory usage and publishes a snapshot; the main server thread merges it
    into Job structs and applies the overuse policy in gpu_tick().
*/
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cgroups.h"
#include "config.h"
#include "error.h"
#include "gpu.h"
#include "gpu_internal.h"
#include "jobs.h"
#include "vec.h"

#ifdef LT_GPU

struct GpuSnapEntry {
  int jobid;
  int gpu_id;
  int64_t cur_bytes;
};

static pthread_t gpu_monitor_thread;
static pthread_mutex_t gpu_monitor_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gpu_monitor_cond = PTHREAD_COND_INITIALIZER;
static int gpu_monitor_started = 0;
static int gpu_monitor_stop_flag = 0;

static struct GpuSnapEntry *gpu_snap = NULL;
static size_t gpu_snap_count = 0;

static void clear_snapshot(void) {
  pthread_mutex_lock(&gpu_monitor_lock);
  free(gpu_snap);
  gpu_snap = NULL;
  gpu_snap_count = 0;
  pthread_mutex_unlock(&gpu_monitor_lock);
}

struct PidJobEntry {
  pid_t proc_pid;
  int jobid;
};

static void gpu_monitor_scan(void) {
  struct CgroupMember *members = NULL;
  size_t nmembers = 0;
  struct PidJobEntry *map = NULL;
  size_t map_count = 0;
  struct GpuVendorApp *apps = NULL;
  int app_count = 0;
  struct GpuSnapEntry *new_snap = NULL;
  size_t new_count = 0;
  size_t new_cap = 0;
  size_t i;
  int j;

  if (cgroups_collect_members(&members, &nmembers) != 0) {
    free(members);
    return;
  }
  if (gpu_device_count() <= 0) {
    free(members);
    clear_snapshot();
    return;
  }
  if (nmembers > 0) {
    map = (struct PidJobEntry *)malloc(nmembers * sizeof(*map));
    if (map == NULL) {
      free(members);
      return;
    }
  }
  for (i = 0; i < nmembers; i++) {
    if (members[i].proc_pid <= 0)
      continue;
    map[map_count].proc_pid = members[i].proc_pid;
    map[map_count].jobid = members[i].jobid;
    map_count++;
  }
  free(members);
  if (map_count == 0) {
    free(map);
    clear_snapshot();
    return;
  }

  if (gpu_vendor_query_apps(&apps, &app_count) != 0) {
    /* Monitoring failure: keep the previous snapshot and retry next period. */
    free(map);
    return;
  }

  for (j = 0; j < app_count; j++) {
    int jobid = -1;
    int gpu_id = -1;
    char norm[GPU_DEVICE_BUSID_MAX];
    int ndev;
    int d;

    for (i = 0; i < map_count; i++) {
      if (map[i].proc_pid == apps[j].pid) {
        jobid = map[i].jobid;
        break;
      }
    }
    if (jobid < 0)
      continue;

    gpu_normalize_busid(apps[j].bus_id, norm, sizeof(norm));
    ndev = gpu_device_count();
    for (d = 0; d < ndev; d++) {
      const struct GpuDevice *dev = gpu_device_at(d);
      if (dev == NULL || !dev->present)
        continue;
      if (strcmp(norm, dev->bus_id) == 0) {
        gpu_id = dev->id;
        break;
      }
    }
    if (gpu_id < 0)
      continue;
    if (apps[j].used_mem <= 0)
      continue;

    for (i = 0; i < new_count; i++) {
      if (new_snap[i].jobid == jobid && new_snap[i].gpu_id == gpu_id) {
        new_snap[i].cur_bytes += apps[j].used_mem;
        break;
      }
    }
    if (i < new_count)
      continue;
    if (new_count == new_cap) {
      size_t ncap = new_cap == 0 ? 16 : new_cap * 2;
      struct GpuSnapEntry *ns =
          (struct GpuSnapEntry *)realloc(new_snap, ncap * sizeof(*new_snap));
      if (ns == NULL) {
        free(new_snap);
        gpu_vendor_free_apps(apps);
        free(map);
        return;
      }
      new_snap = ns;
      new_cap = ncap;
    }
    new_snap[new_count].jobid = jobid;
    new_snap[new_count].gpu_id = gpu_id;
    new_snap[new_count].cur_bytes = apps[j].used_mem;
    new_count++;
  }

  gpu_vendor_free_apps(apps);
  free(map);

  pthread_mutex_lock(&gpu_monitor_lock);
  free(gpu_snap);
  gpu_snap = new_snap;
  gpu_snap_count = new_count;
  pthread_mutex_unlock(&gpu_monitor_lock);
}

static int monitor_interval_seconds(void) {
  const struct LtGpuConfig *cfg = config_gpu();
  int interval = DEFAULT_GPU_MONITOR_INTERVAL;

  if (cfg != NULL && cfg->monitor_interval > 0)
    interval = cfg->monitor_interval;
  if (interval < 1)
    interval = 1;
  return interval;
}

static void *gpu_monitor_main(void *arg) {
  (void)arg;
  for (;;) {
    int stop;
    int interval;
    struct timespec ts;

    gpu_monitor_scan();

    interval = monitor_interval_seconds();
    pthread_mutex_lock(&gpu_monitor_lock);
    stop = gpu_monitor_stop_flag;
    if (!stop) {
      if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        ts.tv_sec += interval;
        pthread_cond_timedwait(&gpu_monitor_cond, &gpu_monitor_lock, &ts);
      } else {
        struct timespec rel;
        rel.tv_sec = interval;
        rel.tv_nsec = 0;
        pthread_cond_timedwait(&gpu_monitor_cond, &gpu_monitor_lock, &rel);
      }
      stop = gpu_monitor_stop_flag;
    }
    pthread_mutex_unlock(&gpu_monitor_lock);
    if (stop)
      break;
  }
  return NULL;
}

void gpu_monitor_start(void) {
  pthread_mutex_lock(&gpu_monitor_lock);
  if (gpu_monitor_started) {
    pthread_mutex_unlock(&gpu_monitor_lock);
    return;
  }
  gpu_monitor_stop_flag = 0;
  gpu_monitor_started = 1;
  pthread_mutex_unlock(&gpu_monitor_lock);
  if (pthread_create(&gpu_monitor_thread, NULL, gpu_monitor_main, NULL) != 0) {
    warning("GPU: cannot create memory monitor thread");
    pthread_mutex_lock(&gpu_monitor_lock);
    gpu_monitor_started = 0;
    pthread_mutex_unlock(&gpu_monitor_lock);
  }
}

void gpu_monitor_stop(void) {
  pthread_t th;
  int join = 0;

  pthread_mutex_lock(&gpu_monitor_lock);
  if (gpu_monitor_started) {
    gpu_monitor_stop_flag = 1;
    th = gpu_monitor_thread;
    join = 1;
    gpu_monitor_started = 0;
  }
  pthread_cond_broadcast(&gpu_monitor_cond);
  pthread_mutex_unlock(&gpu_monitor_lock);
  if (join)
    pthread_join(th, NULL);
  clear_snapshot();
}

void gpu_tick(void) {
  struct GpuSnapEntry *local = NULL;
  size_t local_count = 0;
  size_t n;
  size_t idx;

  pthread_mutex_lock(&gpu_monitor_lock);
  if (gpu_snap_count > 0) {
    local = (struct GpuSnapEntry *)malloc(gpu_snap_count * sizeof(*local));
    if (local == NULL) {
      pthread_mutex_unlock(&gpu_monitor_lock);
      return;
    }
    memcpy(local, gpu_snap, gpu_snap_count * sizeof(*local));
    local_count = gpu_snap_count;
  }
  pthread_mutex_unlock(&gpu_monitor_lock);

  n = vec_size(&active_jobs);
  for (idx = 0; idx < n; idx++) {
    struct Job *p = (struct Job *)vec_get(&active_jobs, idx);
    struct GpuJob *g;
    int count;
    int i;
    int db_dirty = 0;
    int any_over = 0;
    const struct LtGpuConfig *cfg;
    int policy;

    if (p == NULL || p->gpu == NULL || !p->gpu->is_gpu)
      continue;
    g = p->gpu;
    count = g->assigned_count;
    if (count <= 0)
      continue;
    if (count > GPU_MAX_DEVICES)
      count = GPU_MAX_DEVICES;

    for (i = 0; i < count; i++) {
      int64_t cur = 0;
      size_t k;

      for (k = 0; k < local_count; k++) {
        if (local[k].jobid == p->jobid &&
            local[k].gpu_id == g->gpu_id[i]) {
          cur = local[k].cur_bytes;
          break;
        }
      }
      if (cur < 0)
        cur = 0;
      g->cur_used[i] = cur;
      if (cur > g->max_used[i]) {
        g->max_used[i] = cur;
        db_dirty = 1;
      }
      if (g->max_used[i] > g->assigned_req_mem[i])
        any_over = 1;
    }

    if (any_over && !g->over_flag) {
      g->over_flag = 1;
      db_dirty = 1;
      for (i = 0; i < count; i++) {
        if (g->max_used[i] > g->assigned_req_mem[i])
          warning("GPU: job %d exceeded requested memory on GPU %d "
                  "(%lld > %lld bytes)", p->jobid, g->gpu_id[i],
                  (long long)g->max_used[i],
                  (long long)g->assigned_req_mem[i]);
      }
    }

    cfg = config_gpu();
    policy = cfg != NULL ? cfg->policy : GPU_OVERUSE_INCREASE;
    if (policy == GPU_OVERUSE_KILL) {
      if (any_over && !g->kill_pending) {
        g->kill_pending = 1;
        db_dirty = 1;
        warning("GPU overuse: killing job %d (policy=kill)", p->jobid);
        if (p->pid > 0) {
          if (p->state == PAUSE)
            cgroups_thaw_job(p);
          if (kill(-p->pid, SIGKILL) != 0)
            kill(p->pid, SIGKILL);
        }
      }
    } else {
      for (i = 0; i < count; i++) {
        if (g->max_used[i] > g->alloc_mem[i]) {
          int64_t delta = g->max_used[i] - g->alloc_mem[i];
          if (gpu_charge_extra(p, i, delta)) {
            db_dirty = 1;
            warning("GPU overuse: job %d GPU %d increased allocated memory "
                    "by %lld bytes (max %lld bytes, now alloc %lld bytes)",
                    p->jobid, g->gpu_id[i], (long long)delta,
                    (long long)g->max_used[i],
                    (long long)g->alloc_mem[i]);
          }
        }
      }
    }

    if (db_dirty)
      gpu_db_upsert(p);
  }
  free(local);
}

#endif /* LT_GPU */
