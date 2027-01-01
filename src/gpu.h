/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    GPU resource management interfaces (generic layer).

    The GPU feature is compiled in only with -DLT_GPU (Makefile GPU=1). A
    plain CPU build does not include any of the GPU implementation files and
    must not reference the functions below.
*/
#ifndef GPU_H
#define GPU_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#define GPU_MAX_DEVICES 64
#define GPU_SPEC_MAX 512
#define GPU_MEM_STR_MAX 32
#define GPU_DEVICE_NAME_MAX 128
#define GPU_DEVICE_UUID_MAX 128
#define GPU_DEVICE_BUSID_MAX 64

enum GpuOverusePolicy {
  GPU_OVERUSE_INCREASE = 0,
  GPU_OVERUSE_KILL = 1,
};

struct Job;
struct User;

#ifdef LT_GPU

/* One discovered/configured GPU device. id is the LocalTasker GPU ID (the
 * number used by GPU_ID / -g / gpu_memory). Discovery fills type, uuid, bus_id
 * and total_mem; used_mem is the amount currently charged by LocalTasker. */
struct GpuDevice {
  int id;
  int present;
  char type[GPU_DEVICE_NAME_MAX];
  char uuid[GPU_DEVICE_UUID_MAX];
  char bus_id[GPU_DEVICE_BUSID_MAX];
  int64_t total_mem; /* bytes */
  int64_t used_mem;  /* bytes charged to running/allocated jobs */
};

/* Per-job GPU state. `req_*` is the client request (-g spec); `assigned_*`
 * describes the GPUs allocated by the scheduler. All array entries in
 * assigned_req_mem, alloc_mem, cur_used and max_used are parallel and indexed
 * by the assignment index (0..assigned_count-1); req_id/req_mem are indexed by
 * the request index (0..req_count-1). req_id == -1 means automatic placement. */
struct GpuJob {
  int is_gpu;
  int req_count;
  int req_id[GPU_MAX_DEVICES];
  int64_t req_mem[GPU_MAX_DEVICES];

  int assigned_count;
  int gpu_id[GPU_MAX_DEVICES];
  int64_t assigned_req_mem[GPU_MAX_DEVICES]; /* requested memory on that GPU */
  int64_t alloc_mem[GPU_MAX_DEVICES];        /* charged memory incl. increase */
  int64_t cur_used[GPU_MAX_DEVICES];         /* latest observed actual bytes */
  int64_t max_used[GPU_MAX_DEVICES];         /* maximum observed actual bytes */

  int accounted;      /* 1 while device used_mem + user gpu_used are charged */
  int over_flag;      /* some GPU used more than requested */
  int kill_pending;   /* overuse kill already issued */
  char spec[GPU_SPEC_MAX]; /* original -g string */
};

/* ---- generic lifecycle / configuration -------------------------------- */

/* Returns 1 when this binary was built with GPU support. */
int gpu_build_enabled(void);

/* Discover GPUs, validate [GPU.config], ensure the shared LocalTasker MPS
 * service, resolve per-user quotas. Safe to call when no GPU is present:
 * gpu_is_available() then returns 0 and GPU jobs are rejected. */
int gpu_init(void);
void gpu_shutdown(void);
int gpu_is_available(void);
int gpu_device_count(void);
const struct GpuDevice *gpu_device_by_id(int id);
const struct GpuDevice *gpu_device_at(int index);
int gpu_device_index(int id);

/* Copy/reload per-user quotas from the raw config string in
 * user->gpu_memory. Called after gpu_init() and after -X config reload. */
void gpu_user_quota_load_all(void);
void gpu_user_quota_load_one(struct User *u);
int64_t gpu_user_quota_limit(const struct User *u, int gpu_id);

/* ---- request parsing / validation / placement ------------------------- */

/* Parse a -g string ("8G,12G", "0=8G,1=12G", "0=8G") into out. Returns 1 on
 * success, 0 on syntax error (err receives a printable reason). req_id is -1
 * for automatic entries. */
int gpu_parse_spec(const char *spec, struct GpuJob *out,
                   char *err, size_t errsz);

/* Validate a parsed request against the configured devices and the user's
 * per-GPU quota limit (not current availability). Returns 1 if valid, 0 and
 * fills err otherwise. Checks count > device count, unknown IDs, duplicate
 * explicit IDs, memory > physical total, memory > user's configured quota. */
int gpu_validate_request(const struct GpuJob *g, const struct User *u,
                         char *err, size_t errsz);

/* Check whether the requested GPUs can all be satisfied right now (device
 * free memory and user's remaining quota), without modifying any accounting.
 * Returns 1 if allocatable, 0 if the job must wait. */
int gpu_request_available(const struct GpuJob *g, const struct User *u);

/* Allocate GPUs/reserve memory for p. Returns 1 when allocated (p->gpu is
 * updated and device/user accounting charged), 0 when resources are
 * currently unavailable (job stays QUEUED), -1 on an internal/config error.
 * The job must already have p->gpu with parsed request information. */
int gpu_job_allocate(struct Job *p, char *err, size_t errsz);

/* Release the charged device/user accounting of p without clearing the
 * recorded assignment/usage (finished jobs keep their GPU record). Idempotent
 * thanks to the accounted flag. Pausing MUST NOT call this. */
void gpu_job_release(struct Job *p);

/* Restart recovery: re-claim device/user accounting for a restored job that
 * was RUNNING/PAUSE with an existing assignment. Returns 1 on success. */
int gpu_job_restore(struct Job *p);

/* Free p->gpu. Also deletes the job's row from the GPU DB table. */
void gpu_job_free(struct Job *p);

/* "NAME=VALUE\n" lines for RUNJOB (malloc'd, *len includes the trailing NUL
 * like s_format_job_env), carrying CUDA_MPS_PINNED_DEVICE_MEM_LIMIT etc.
 * Returns NULL if p is not a GPU job. */
char *gpu_job_format_env(const struct Job *p, int *len);

/* ---- display helpers --------------------------------------------------- */

/* "GPU: [10%][10%]..." (no trailing newline). Returns 0 when no GPU. */
int gpu_format_status(char *buf, size_t size);
/* Multi-line --gpu-detail text (malloc'd), one GPU per line. */
char *gpu_format_detail(void);
/* Multi-line GPU section for -i / JSON-ish info (malloc'd) or NULL. */
char *gpu_format_job_info(const struct Job *p);

/* ---- lifecycle hooks called by the main thread ------------------------- */

/* Start/stop the independent memory-monitoring thread. */
void gpu_monitor_start(void);
void gpu_monitor_stop(void);
/* Main-thread tick: merge monitor measurements into active Job structs,
 * apply the configured overuse policy (increase/kill), and persist updated
 * max usage. Cheap; called once per server loop iteration. */
void gpu_tick(void);

/* ---- GPU device isolation through cgroups -------------------------------
 * Every job gets a device policy on its job cgroup: CPU-only jobs are denied
 * all GPU device nodes, and GPU jobs may only reach their assigned GPU(s) plus
 * shared control nodes. cgroup v2 uses a BPF_PROG_TYPE_CGROUP_DEVICE program;
 * cgroup v1 uses the devices controller (see gpu_cgroups.c). */
int gpu_cgroups_init(void);
/* Attach/configure the device policy for p's cgroup. `cgroup_dir` is the v2
 * job cgroup directory (ignored by the v1 devices path). Returns 0 on success,
 * nonzero if enforcement could not be applied (degraded, job still runs). */
int gpu_cgroups_enforce_job(const struct Job *p, const char *cgroup_dir);
void gpu_cgroups_restore_active(void);
void gpu_cgroups_cleanup_job(const struct Job *p);
void gpu_cgroups_cleanup_all(void);

/* ---- SQLite GPU table -------------------------------------------------- */

int gpu_db_init(void);
int gpu_db_upsert(const struct Job *p);
int gpu_db_delete(int jobid);
int gpu_db_load(struct Job *p);

#else /* !LT_GPU */

static inline int gpu_build_enabled(void) { return 0; }

#endif /* LT_GPU */

#endif /* GPU_H */
