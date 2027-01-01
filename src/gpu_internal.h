/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Internal GPU interfaces shared between gpu.c, the vendor backend and the
    memory monitor. Not part of the public contract in gpu.h.
*/
#ifndef GPU_INTERNAL_H
#define GPU_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#include "gpu.h"

#ifdef LT_GPU

/* Dedicated LocalTasker MPS service directories (all GPU jobs share one MPS
 * server started by the hub, never one per job). */
#define GPU_MPS_PIPE_DIR "/tmp/localtasker-mps"
#define GPU_MPS_LOG_DIR  "/tmp/localtasker-mps/log"

/* One compute process reported by a vendor query. bus_id identifies the
 * physical GPU; the monitor maps it back to the LocalTasker GPU ID using the
 * bus-id table built at init time. */
struct GpuVendorApp {
  pid_t pid;
  char bus_id[GPU_DEVICE_BUSID_MAX];
  int64_t used_mem; /* bytes */
};

/* A vendor backend implements these operations. Adding another GPU vendor
 * only requires a new backend file exposing a struct GpuVendorOps like
 * gpu_nvidia_ops() and selecting it in gpu_init(). */
struct GpuVendorOps {
  const char *name;
  /* Discover GPUs. Fill out[0..*count-1] with id (vendor device index),
   * type, uuid, normalized bus_id and total_mem in bytes. Return 0 on success
   * and -1 on failure. A successful run with no GPUs sets *count = 0. */
  int (*discover)(struct GpuDevice *out, int max, int *count);
  /* Ensure the shared LocalTasker MPS server is running. Must not fail the
   * server startup when the MPS tooling is unavailable. Returns 0. */
  int (*mps_ensure)(void);
  /* Stop the shared MPS server only if this process started it. */
  void (*mps_shutdown)(void);
  /* Query current compute-app process list. Allocates *apps (caller frees
   * with free_apps) and sets *count. Returns 0 on success, -1 on failure. */
  int (*query_apps)(struct GpuVendorApp **apps, int *count);
  void (*free_apps)(struct GpuVendorApp *apps);
};

const struct GpuVendorOps *gpu_nvidia_ops(void);
const struct GpuVendorOps *gpu_current_vendor(void);

/* Wrappers used by gpu_monitor.c so it does not depend on the vendor file. */
int gpu_vendor_query_apps(struct GpuVendorApp **apps, int *count);
void gpu_vendor_free_apps(struct GpuVendorApp *apps);

/* Returns 1 while the shared LocalTasker MPS server is known to be running.
 * gpu.c only exports CUDA_MPS_PIPE_DIRECTORY to jobs when this is true. */
int gpu_mps_is_active(void);

/* Normalize a PCI bus id (trim whitespace, lowercase) for matching
 * nvidia-smi --query-compute-apps output against init-time discovery data. */
void gpu_normalize_busid(const char *in, char *out, size_t outsz);

/* Overuse "increase" policy helper: charge extra bytes to one assigned GPU of
 * job p (job alloc_mem, device used_mem and user gpu_used). Called by the
 * main thread from gpu_tick(). Returns 1 when charged, 0 when invalid. */
int gpu_charge_extra(struct Job *p, int assign_idx, int64_t extra);

#endif /* LT_GPU */

#endif /* GPU_INTERNAL_H */
