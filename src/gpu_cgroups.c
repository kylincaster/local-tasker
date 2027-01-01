/*
    LocalTasker - GPU device access restriction through cgroups.

    The scheduler isolates GPU device nodes per job:
      - CPU-only jobs (no -g) may not open any GPU device at all.
      - GPU jobs may only open the GPUs assigned to them (plus shared control
        nodes such as /dev/nvidiactl, /dev/nvidia-uvm*, /dev/nvidia-modeset,
        /dev/nvidia-caps/... and, on WSL, /dev/dxg).
      - Attempts to access another GPU (e.g. /dev/nvidia1 for a job assigned
        GPU 0) are denied by the kernel.

    cgroup v2: a BPF_PROG_TYPE_CGROUP_DEVICE program is generated per job and
    attached to the job's cgroup directory before the job PID is moved in.
    cgroup v1: the devices controller (devices.deny) is used in a per-job
    devices/LOCALTASKER_<jobid>_<pid> group. The group starts with the
    inherited allow-all policy, so the policy is expressed as deny exceptions:
    exact `(major, minor)` denies for every device the job must not reach.

    Kernel v1 devices-controller semantics matter here: in a default-allow
    cgroup, writing devices.deny adds a deny exception, while devices.allow
    only removes an exception whose type, major and minor match exactly. A
    wildcard deny (`c 195:* rwm`) therefore cannot be carved out for a GPU
    job by later writing `c 195:0 rwm` to devices.allow — the wildcard entry
    stays in the exception list. We consequently deny the NVIDIA major (195)
    minor-by-minor (0..255), skipping only the job's assigned GPU minors and
    the shared control minors 254/255; non-195 GPU nodes (uvm/caps/dxg/...)
    are denied exactly unless the policy allows them (shared control nodes for
    GPU jobs). The same exact-pair denies also work when the parent cgroup is
    default-deny: there devices.deny removes matching inherited allow entries.

    Verified end-to-end GPU scheduling and rule generation on a v1-built
    server via tools/gpu-v1-selftest.sh (non-root, emulated cgroup files) and
    the v1 branch of tools/gpu-root-selftest.sh (root, real devices
    controller). The latter verifies the kernel's actual enforcement:
      1. `make CGROUP_V2=0 GPU=1` builds cleanly and the server starts as root.
      2. A pure CPU job in devices/<group> cannot open /dev/nvidia* or
         /dev/dxg; CUDA initialization fails.
      3. A GPU job may open only its assigned /dev/nvidia<id> plus shared
         control nodes, and opening a synthetic other GPU (e.g. 195:1) fails.
      4. Pause/resume retains the group; SIGKILL hub + restart restores rules
         and gpu_cgroups_cleanup_all() removes stale dead groups; normal job
         completion removes devices/<group>.
      5. For WSL, /dev/dxg (10:258) is denied for CPU jobs and allowed only
         for GPU jobs.
*/
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#include <linux/bpf.h>

#include "config.h"
#include "cgroups.h"
#include "error.h"
#include "gpu.h"
#include "gpu_internal.h"
#include "jobs.h"
#include "user.h"
#include "vec.h"

#ifdef LT_GPU

#ifndef CGROUP_PATTERN
#define CGROUP_PATTERN "LOCALTASKER_%d_%d"
#endif

/* ---- device table ------------------------------------------------------ */

#define GCG_MAX_NODES 64

struct GcgDevNode {
  uint32_t major;
  uint32_t minor;
  int gpu_specific; /* a node whose access must follow the job's GPU grant */
  int shared;        /* needed by every GPU job (control / uvm / caps / dxg) */
  int gpu_id;        /* >=0 for /dev/nvidia<id>, else -1 */
  char name[96];
};

static struct GcgDevNode gcg_nodes[GCG_MAX_NODES];
static int gcg_node_count = 0;
static int gcg_inited = 0;

#ifdef CGROUP_V2
static int gcg_bpf_warned = 0;
#else
static int gcg_v1_warned = 0;
#endif

static void gcg_add_node(uint32_t major, uint32_t minor, int gpu_specific,
                         int shared, int gpu_id, const char *name) {
  int i;

  for (i = 0; i < gcg_node_count; i++) {
    if (gcg_nodes[i].major == major && gcg_nodes[i].minor == minor) {
      /* Same device reached under another name: keep the strongest policy
       * (GPU-specific wins, shared helps GPU jobs, per-GPU id kept). */
      if (gpu_specific && !gcg_nodes[i].gpu_specific)
        gcg_nodes[i].gpu_specific = 1;
      if (shared)
        gcg_nodes[i].shared = 1;
      if (gpu_id >= 0 && gcg_nodes[i].gpu_id < 0)
        gcg_nodes[i].gpu_id = gpu_id;
      return;
    }
  }
  if (gcg_node_count >= GCG_MAX_NODES)
    return;
  memset(&gcg_nodes[gcg_node_count], 0, sizeof(gcg_nodes[0]));
  gcg_nodes[gcg_node_count].major = major;
  gcg_nodes[gcg_node_count].minor = minor;
  gcg_nodes[gcg_node_count].gpu_specific = gpu_specific;
  gcg_nodes[gcg_node_count].shared = shared;
  gcg_nodes[gcg_node_count].gpu_id = gpu_id;
  if (name != NULL)
    snprintf(gcg_nodes[gcg_node_count].name,
             sizeof(gcg_nodes[gcg_node_count].name), "%s", name);
  gcg_node_count++;
}

static int gcg_node_gpu_id(const char *name) {
  const char *p;
  char *end;
  long v;

  if (strncmp(name, "nvidia", 6) != 0)
    return -1;
  p = name + 6;
  if (*p == '\0' || *p == '-')
    return -1;
  errno = 0;
  v = strtol(p, &end, 10);
  if (errno != 0 || end == p || *end != '\0' || v < 0 || v >= GPU_MAX_DEVICES)
    return -1;
  return (int)v;
}

static int gcg_is_shared_name(const char *path, const char *name) {
  if (strcmp(name, "nvidiactl") == 0 ||
      strcmp(name, "nvidia-uvm") == 0 ||
      strcmp(name, "nvidia-uvm-tools") == 0 ||
      strcmp(name, "nvidia-modeset") == 0)
    return 1;
  /* Capability nodes live under /dev/nvidia-caps/nvidia-capN: the basename
   * is "nvidia-capN", so identify them by path, not just by basename. */
  if (strncmp(path, "/dev/nvidia-caps/", 17) == 0)
    return 1;
  if (strncmp(name, "nvidia-caps", 11) == 0)
    return 1;
  if (strcmp(name, "dxg") == 0)
    return 1;
  return 0;
}

static void gcg_scan_path(const char *path) {
  struct stat st;
  const char *base;

  if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode))
    return;
  base = strrchr(path, '/');
  base = base != NULL ? base + 1 : path;
  gcg_add_node((uint32_t)major(st.st_rdev), (uint32_t)minor(st.st_rdev), 1,
               gcg_is_shared_name(path, base), gcg_node_gpu_id(base), path);
}

static void gcg_scan_devices(void) {
  DIR *dir;
  struct dirent *ent;
  char path[PATH_MAX];
  int i;

  gcg_node_count = 0;
  dir = opendir("/dev");
  if (dir != NULL) {
    while ((ent = readdir(dir)) != NULL) {
      if (strncmp(ent->d_name, "nvidia", 6) == 0) {
        snprintf(path, sizeof(path), "/dev/%s", ent->d_name);
        gcg_scan_path(path);
      } else if (strcmp(ent->d_name, "dxg") == 0) {
        snprintf(path, sizeof(path), "/dev/%s", ent->d_name);
        gcg_scan_path(path);
      }
    }
    closedir(dir);
  }
  /* Individual /dev/nvidia-caps entries are capability nodes; scan them too. */
  dir = opendir("/dev/nvidia-caps");
  if (dir != NULL) {
    while ((ent = readdir(dir)) != NULL) {
      if (ent->d_name[0] == '.')
        continue;
      snprintf(path, sizeof(path), "/dev/nvidia-caps/%s", ent->d_name);
      gcg_scan_path(path);
    }
    closedir(dir);
  }

  /* Always gate the NVIDIA device major, even when the nodes do not exist in
   * /dev at server start: a GPU job gets only the allowed minors (assigned
   * GPU + control nodes); CPU jobs get none. Add the well-known shared control
   * minors so a native NVIDIA host works before/without node discovery. */
  gcg_add_node(195, 255, 1, 1, -1, "nvidiactl");
  gcg_add_node(195, 254, 1, 1, -1, "nvidia-modeset");
  /* WSL exposes the GPU through /dev/dxg (misc 10:258). The scan adds it when
   * present; the static entry covers hosts where the node is created later. */
  gcg_add_node(10, 258, 1, 1, -1, "dxg");
  for (i = 0; i < gpu_device_count(); i++) {
    const struct GpuDevice *dev = gpu_device_at(i);
    char path[64];
    struct stat st;
    if (dev == NULL)
      continue;
    snprintf(path, sizeof(path), "/dev/nvidia%d", dev->id);
    if (stat(path, &st) == 0 && S_ISCHR(st.st_mode)) {
      gcg_add_node((uint32_t)major(st.st_rdev), (uint32_t)minor(st.st_rdev), 1,
                   0, dev->id, path);
    } else {
      gcg_add_node(195, (uint32_t)dev->id, 1, 0, dev->id, path);
    }
  }
}

struct GcgPair {
  uint32_t major;
  uint32_t minor;
};

struct GcgPolicy {
  struct GcgPair restricted[GCG_MAX_NODES + 4];
  int nrestricted;
  struct GcgPair allowed[GCG_MAX_NODES + 4];
  int nallowed;
};

static void gcg_pair_add(struct GcgPair *arr, int *n, int max,
                         uint32_t major, uint32_t minor) {
  int i;
  for (i = 0; i < *n; i++)
    if (arr[i].major == major && arr[i].minor == minor)
      return;
  if (*n < max) {
    arr[*n].major = major;
    arr[*n].minor = minor;
    (*n)++;
  }
}

static void gcg_build_policy(const struct Job *p, struct GcgPolicy *pol) {
  int i;
  int is_gpu = (p != NULL && p->gpu != NULL && p->gpu->is_gpu);
  int assigned = is_gpu ? p->gpu->assigned_count : 0;

  memset(pol, 0, sizeof(*pol));
  if (assigned < 0)
    assigned = 0;
  if (assigned > GPU_MAX_DEVICES)
    assigned = GPU_MAX_DEVICES;

  /* Restricted pairs are exactly the GPU device nodes plus the NVIDIA major
   * rule (major 195 is handled in the BPF program unconditionally). */
  for (i = 0; i < gcg_node_count; i++) {
    if (gcg_nodes[i].major != 195) {
      gcg_pair_add(pol->restricted, &pol->nrestricted,
                   (int)(sizeof(pol->restricted) / sizeof(pol->restricted[0])),
                   gcg_nodes[i].major, gcg_nodes[i].minor);
    }
  }

  if (!is_gpu || assigned == 0)
    return; /* CPU job (or unassigned GPU job): no GPU device is allowed */

  for (i = 0; i < gcg_node_count; i++) {
    if (!gcg_nodes[i].shared)
      continue;
    gcg_pair_add(pol->allowed, &pol->nallowed,
                 (int)(sizeof(pol->allowed) / sizeof(pol->allowed[0])),
                 gcg_nodes[i].major, gcg_nodes[i].minor);
  }
  for (i = 0; i < assigned; i++) {
    int id = p->gpu->gpu_id[i];
    int j;
    int found = 0;
    if (id < 0 || id >= GPU_MAX_DEVICES)
      continue;
    for (j = 0; j < gcg_node_count; j++) {
      if (gcg_nodes[j].gpu_id == id) {
        gcg_pair_add(pol->allowed, &pol->nallowed,
                     (int)(sizeof(pol->allowed) / sizeof(pol->allowed[0])),
                     gcg_nodes[j].major, gcg_nodes[j].minor);
        found = 1;
      }
    }
    if (!found) {
      gcg_pair_add(pol->allowed, &pol->nallowed,
                   (int)(sizeof(pol->allowed) / sizeof(pol->allowed[0])), 195,
                   (uint32_t)id);
    }
  }
}

#ifdef CGROUP_V2

/* ---- cgroup v2: BPF_PROG_TYPE_CGROUP_DEVICE ---------------------------- */

#define BPF_RAW_INSN(CODE, DST, SRC, OFF, IMM) \
  ((struct bpf_insn){.code = (CODE), .dst_reg = (DST), .src_reg = (SRC), \
                     .off = (OFF), .imm = (IMM)})
#define BPF_MOV64_IMM(DST, IMM) \
  BPF_RAW_INSN(BPF_ALU64 | BPF_MOV | BPF_K, DST, 0, 0, IMM)
#define BPF_ALU64_IMM(OP, DST, IMM) \
  BPF_RAW_INSN(BPF_ALU64 | (OP) | BPF_K, DST, 0, 0, IMM)
#define BPF_LDX_MEM(SIZE, DST, SRC, OFF) \
  BPF_RAW_INSN(BPF_LDX | BPF_MEM | (SIZE), DST, SRC, OFF, 0)
#define BPF_JMP_IMM(OP, DST, IMM, OFF) \
  BPF_RAW_INSN(BPF_JMP | (OP) | BPF_K, DST, 0, OFF, IMM)
#define BPF_JMP_A(OFF) BPF_RAW_INSN(BPF_JMP | BPF_JA, 0, 0, OFF, 0)
#define BPF_EXIT_INSN() BPF_RAW_INSN(BPF_JMP | BPF_EXIT, 0, 0, 0, 0)

struct GcgBpfBuilder {
  struct bpf_insn insn[1024];
  int n;
  int allow_label;
  int check_label;
  struct {
    int insn;
    int target; /* 0 = ALLOW, 1 = CHECK */
  } fixups[256];
  int nfix;
};

static int gcg_bpf_emit(struct GcgBpfBuilder *b, struct bpf_insn i) {
  if (b->n >= (int)(sizeof(b->insn) / sizeof(b->insn[0])))
    return -1;
  b->insn[b->n++] = i;
  return 0;
}

static void gcg_bpf_fix(struct GcgBpfBuilder *b, int insn, int target) {
  if (b->nfix < (int)(sizeof(b->fixups) / sizeof(b->fixups[0]))) {
    b->fixups[b->nfix].insn = insn;
    b->fixups[b->nfix].target = target;
    b->nfix++;
  }
}

static int gcg_build_bpf_program(const struct GcgPolicy *pol,
                                 struct GcgBpfBuilder *b) {
  int i;

  memset(b, 0, sizeof(*b));
  b->allow_label = -1;
  b->check_label = -1;

  /* r1 holds ctx (struct bpf_cgroup_dev_ctx). */
  gcg_bpf_emit(b, BPF_LDX_MEM(BPF_W, 2, 1, 4)); /* r2 = major */
  if (gcg_bpf_emit(b, BPF_LDX_MEM(BPF_W, 3, 1, 8)) != 0) return -1; /* minor */
  if (gcg_bpf_emit(b, BPF_LDX_MEM(BPF_W, 4, 1, 0)) != 0) return -1; /* access_type */
  if (gcg_bpf_emit(b, BPF_ALU64_IMM(BPF_AND, 4, 0xffff)) != 0) return -1;
  {
    /* Only character devices are subject to the GPU gate. */
    int idx = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_IMM(BPF_JNE, 4, (int)BPF_DEVCG_DEV_CHAR, 0)) != 0)
      return -1;
    gcg_bpf_fix(b, idx, 0); /* -> ALLOW */
  }

  /* NVIDIA major 195 is always GPU-specific: check the allow list. */
  {
    int idx = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_IMM(BPF_JEQ, 2, 195, 0)) != 0)
      return -1;
    gcg_bpf_fix(b, idx, 1); /* -> CHECK */
  }

  /* Other scanned GPU-specific nodes (uvm/caps/dxg/...): if matched, CHECK. */
  for (i = 0; i < pol->nrestricted; i++) {
    int start = b->n;
    int j1, j2, j3;
    j1 = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_IMM(BPF_JNE, 2, (int)pol->restricted[i].major, 0)) != 0)
      return -1;
    j2 = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_IMM(BPF_JNE, 3, (int)pol->restricted[i].minor, 0)) != 0)
      return -1;
    j3 = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_A(0)) != 0) return -1;
    /* Fixup the two JNE to skip this block (to b->n), and JA -> CHECK. */
    b->insn[j1].off = (int16_t)(b->n - (j1 + 1));
    b->insn[j2].off = (int16_t)(b->n - (j2 + 1));
    gcg_bpf_fix(b, j3, 1);
    (void)start;
  }
  /* Not GPU-specific at all -> allow. */
  {
    int idx = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_A(0)) != 0) return -1;
    gcg_bpf_fix(b, idx, 0);
  }

  /* CHECK label: only explicitly allowed device pairs pass. */
  b->check_label = b->n;
  for (i = 0; i < pol->nallowed; i++) {
    int j1, j2, j3;
    j1 = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_IMM(BPF_JNE, 2, (int)pol->allowed[i].major, 0)) != 0)
      return -1;
    j2 = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_IMM(BPF_JNE, 3, (int)pol->allowed[i].minor, 0)) != 0)
      return -1;
    j3 = b->n;
    if (gcg_bpf_emit(b, BPF_JMP_A(0)) != 0) return -1;
    b->insn[j1].off = (int16_t)(b->n - (j1 + 1));
    b->insn[j2].off = (int16_t)(b->n - (j2 + 1));
    gcg_bpf_fix(b, j3, 0); /* -> ALLOW */
  }
  /* Fall through: deny. */
  if (gcg_bpf_emit(b, BPF_MOV64_IMM(0, 0)) != 0) return -1;
  if (gcg_bpf_emit(b, BPF_EXIT_INSN()) != 0) return -1;

  b->allow_label = b->n;
  if (gcg_bpf_emit(b, BPF_MOV64_IMM(0, 1)) != 0) return -1;
  if (gcg_bpf_emit(b, BPF_EXIT_INSN()) != 0) return -1;

  for (i = 0; i < b->nfix; i++) {
    int idx = b->fixups[i].insn;
    int target = b->fixups[i].target == 0 ? b->allow_label : b->check_label;
    int off = target - (idx + 1);
    if (idx < 0 || idx >= b->n || off < INT16_MIN || off > INT16_MAX)
      return -1;
    b->insn[idx].off = (int16_t)off;
  }
  return 0;
}

static int gcg_bpf_load_program(const struct GcgPolicy *pol) {
  struct GcgBpfBuilder b;
  union bpf_attr attr;
  char logbuf[2048];
  int fd;

  if (gcg_build_bpf_program(pol, &b) != 0)
    return -1;
  memset(&attr, 0, sizeof(attr));
  memset(logbuf, 0, sizeof(logbuf));
  attr.prog_type = BPF_PROG_TYPE_CGROUP_DEVICE;
  attr.expected_attach_type = BPF_CGROUP_DEVICE;
  attr.insn_cnt = (uint32_t)b.n;
  attr.insns = (uint64_t)(uintptr_t)b.insn;
  attr.license = (uint64_t)(uintptr_t)"GPL";
  attr.log_buf = (uint64_t)(uintptr_t)logbuf;
  attr.log_size = sizeof(logbuf);
  attr.log_level = 1;
  fd = (int)syscall(__NR_bpf, BPF_PROG_LOAD, &attr, sizeof(attr));
  if (fd < 0 && !gcg_bpf_warned) {
    gcg_bpf_warned = 1;
    warning("GPU cgroup device filter: BPF_PROG_LOAD failed: %s%s%s",
            strerror(errno), logbuf[0] ? " | " : "",
            logbuf[0] ? logbuf : "");
  }
  return fd;
}

static int gcg_v2_attach(const struct Job *p, const char *cgroup_dir) {
  struct GcgPolicy pol;
  union bpf_attr attr;
  int progfd;
  int dirfd;
  int rc;

  if (cgroup_dir == NULL || cgroup_dir[0] == '\0')
    return -1;
  gcg_build_policy(p, &pol);
  progfd = gcg_bpf_load_program(&pol);
  if (progfd < 0)
    return -1;
  dirfd = open(cgroup_dir, O_RDONLY | O_DIRECTORY);
  if (dirfd < 0) {
    if (!gcg_bpf_warned) {
      gcg_bpf_warned = 1;
      warning("GPU cgroup device filter: cannot open cgroup '%s': %s",
              cgroup_dir, strerror(errno));
    }
    close(progfd);
    return -1;
  }
  memset(&attr, 0, sizeof(attr));
  attr.target_fd = (uint32_t)dirfd;
  attr.attach_bpf_fd = (uint32_t)progfd;
  attr.attach_type = BPF_CGROUP_DEVICE;
  /* ALLOW_MULTI keeps re-attaching on restart harmless (same policy) instead
   * of failing with EBUSY against a program that survived a crash. */
  attr.attach_flags = BPF_F_ALLOW_MULTI;
  rc = (int)syscall(__NR_bpf, BPF_PROG_ATTACH, &attr, sizeof(attr));
  if (rc != 0 && !gcg_bpf_warned) {
    gcg_bpf_warned = 1;
    warning("GPU cgroup device filter: BPF_PROG_ATTACH on '%s' failed: %s",
            cgroup_dir, strerror(errno));
  }
  close(dirfd);
  close(progfd);
  return rc == 0 ? 0 : -1;
}

#else /* !CGROUP_V2: cgroup v1 devices controller */

static const char *gcg_v1_devices_root(void) {
  static char root[512];
#ifndef LT_CGROUP_ROOT
#define LT_CGROUP_ROOT "/sys/fs/cgroup"
#endif
  snprintf(root, sizeof(root), "%s/devices", LT_CGROUP_ROOT);
  return root;
}

static int gcg_v1_write_file(const char *path, const char *fmt, ...) {
  char buf[256];
  va_list ap;
  int len;
  int fd;
  int saved_errno = 0;
  ssize_t w;

  va_start(ap, fmt);
  len = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (len <= 0 || len >= (int)sizeof(buf)) {
    errno = EINVAL;
    return -1;
  }
  /* cgroupfs command files are written with offset 0 (no O_APPEND): the
   * kernel parses the buffer as a rule string rather than file content. */
  fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0)
    return -1;
  do {
    w = write(fd, buf, (size_t)len);
  } while (w < 0 && errno == EINTR);
  if (w != len)
    saved_errno = errno ? errno : EIO;
  close(fd);
  if (w != len) {
    errno = saved_errno;
    return -1;
  }
  return 0;
}

static int gcg_v1_group_has_pid(const char *procs_path, pid_t pid) {
  FILE *fp = fopen(procs_path, "r");
  char line[64];
  int found = 0;

  if (fp == NULL)
    return 0;
  while (fgets(line, sizeof(line), fp) != NULL) {
    if (atoi(line) == (int)pid) {
      found = 1;
      break;
    }
  }
  fclose(fp);
  return found;
}

#define GCG_NVIDIA_MAJOR       195u
#define GCG_NVIDIA_MAX_MINOR   255u

static int gcg_policy_allows(const struct GcgPolicy *pol, uint32_t major,
                             uint32_t minor) {
  int i;
  for (i = 0; i < pol->nallowed; i++) {
    if (pol->allowed[i].major == major && pol->allowed[i].minor == minor)
      return 1;
  }
  return 0;
}

/* Write one exact deny rule and report the path/pair on failure. */
static int gcg_v1_deny_pair(const char *deny_path, uint32_t major,
                            uint32_t minor) {
  if (gcg_v1_write_file(deny_path, "c %u:%u rwm\n", major, minor) != 0) {
    warning("GPU cgroup v1 device filter: cannot write %s "
            "(c %u:%u rwm): %s", deny_path, major, minor, strerror(errno));
    return -1;
  }
  return 0;
}

/* Build the same policy as the v2 BPF program using devices.deny rules.
 * Under the inherited default-allow policy every deny is an exact-pair
 * exception: deny all NVIDIA minors except assigned GPUs/shared control
 * minors, and deny every other GPU-specific pair that is not allowed. No
 * devices.allow write is needed (and a wildcard deny cannot be carved out;
 * see the kernel-semantics note in the file header). */
static int gcg_v1_attach(const struct Job *p) {
  struct GcgPolicy pol;
  char group[64];
  char path[512];
  char deny_path[512];
  char procs_path[512];
  uint32_t minor;
  int i;
  int existed = 0;
  const char *root = gcg_v1_devices_root();

  if (access(root, W_OK) != 0) {
    if (!gcg_v1_warned) {
      gcg_v1_warned = 1;
      warning("GPU cgroup v1 device filter: '%s' unavailable (%s); GPU "
              "access restriction disabled", root, strerror(errno));
    }
    return 0;
  }

  /* Refresh the node table so control nodes created after server start
   * (nvidia-uvm, nvidia-caps, ...) are covered by the policy. */
  gcg_scan_devices();
  gcg_build_policy(p, &pol);

  snprintf(group, sizeof(group), CGROUP_PATTERN, p->jobid, p->pid);
  snprintf(path, sizeof(path), "%s/%s", root, group);
  if (mkdir(path, 0755) != 0) {
    if (errno == EEXIST) {
      existed = 1;
    } else {
      warning("GPU cgroup v1 device filter: cannot create %s: %s", path,
              strerror(errno));
      return -1;
    }
  }
  snprintf(deny_path, sizeof(deny_path), "%s/devices.deny", path);
  snprintf(procs_path, sizeof(procs_path), "%s/cgroup.procs", path);

  /* Crash-restart restore: a surviving group that already has this PID was
   * fully configured before the crash (rules are written before the PID is
   * attached), so rewriting deny rules would briefly drop the assigned GPU
   * from a running job. Keep the persisted rules in that case. */
  if (existed && gcg_v1_group_has_pid(procs_path, p->pid))
    return 0;

  /* NVIDIA major 195: deny every minor except the job's assigned GPUs and
   * shared control minors (nvidiactl=255, nvidia-modeset=254). Under the
   * inherited default-allow policy an exact deny exception is the only way to
   * carve out a specific GPU; `c 195:* rwm` would also block the assigned GPU
   * and devices.allow cannot override it (see header comment). */
  for (minor = 0; minor <= GCG_NVIDIA_MAX_MINOR; minor++) {
    if (gcg_policy_allows(&pol, GCG_NVIDIA_MAJOR, minor))
      continue;
    if (gcg_v1_deny_pair(deny_path, GCG_NVIDIA_MAJOR, minor) != 0)
      return -1;
  }
  /* Other scanned GPU-specific nodes (uvm/caps/dxg/...): deny exact pairs
   * unless this job's policy explicitly allows them (shared nodes for GPU
   * jobs). */
  for (i = 0; i < pol.nrestricted; i++) {
    if (gcg_policy_allows(&pol, pol.restricted[i].major,
                          pol.restricted[i].minor))
      continue;
    if (gcg_v1_deny_pair(deny_path, pol.restricted[i].major,
                         pol.restricted[i].minor) != 0)
      return -1;
  }
  if (gcg_v1_write_file(procs_path, "%d\n", (int)p->pid) != 0) {
    warning("GPU cgroup v1 device filter: cannot attach pid %d to %s: %s",
            (int)p->pid, path, strerror(errno));
    return -1;
  }
  return 0;
}

static void gcg_v1_cleanup_group(const char *group) {
  char path[512];
  int i;

  snprintf(path, sizeof(path), "%s/%s", gcg_v1_devices_root(), group);
  for (i = 0; i < 100; i++) {
    if (rmdir(path) == 0 || errno == ENOENT)
      return;
    if (errno != EBUSY) {
      warning("GPU cgroup v1 device filter: cannot remove %s: %s", path,
              strerror(errno));
      return;
    }
    usleep(50000);
  }
  /* If the CPU/freezer cleanup already killed the job's children this should
   * only happen for a genuinely stuck task; leave a diagnostic for the v1
   * validation pass rather than failing the whole cleanup path. */
  warning("GPU cgroup v1 device filter: cannot remove %s after retries "
          "(EBUSY: process still attached?)", path);
}

#endif /* CGROUP_V2 */

/* ---- public hooks ------------------------------------------------------ */

int gpu_cgroups_init(void) {
  if (gcg_inited)
    return 0;
  gcg_inited = 1;
  gcg_scan_devices();
#ifdef CGROUP_V2
  /* Probe availability once? Programs are loaded lazily per job so startup
   * never depends on BPF unless a job actually runs. */
#else
  (void)gcg_v1_devices_root();
#endif
  return 0;
}

int gpu_cgroups_enforce_job(const struct Job *p, const char *cgroup_dir) {
  if (!gcg_inited)
    gpu_cgroups_init();
  if (p == NULL || p->jobid <= 0 || p->pid <= 0)
    return -1;
#ifdef CGROUP_V2
  return gcg_v2_attach(p, cgroup_dir);
#else
  (void)cgroup_dir;
  return gcg_v1_attach(p);
#endif
}

void gpu_cgroups_cleanup_job(const struct Job *p) {
  if (p == NULL || p->jobid <= 0 || p->pid <= 0)
    return;
#ifdef CGROUP_V2
  /* Removing the job cgroup directory releases the attached BPF program. */
  (void)p;
#else
  {
    char group[64];
    snprintf(group, sizeof(group), CGROUP_PATTERN, p->jobid, p->pid);
    gcg_v1_cleanup_group(group);
  }
#endif
}

void gpu_cgroups_cleanup_all(void) {
#ifdef CGROUP_V2
  /* No separate hierarchy on v2; cgroups_clean_all_finished() removes the job
   * directories and with them the attached BPF programs. */
#else
  DIR *dir;
  struct dirent *ent;
  char base[512];
  char procpath[64];

  snprintf(base, sizeof(base), "%s", gcg_v1_devices_root());
  dir = opendir(base);
  if (dir == NULL)
    return;
  while ((ent = readdir(dir)) != NULL) {
    int jobid = 0;
    pid_t pid = 0;
    int consumed = 0;
    if (sscanf(ent->d_name, CGROUP_PATTERN "%n", &jobid, &pid, &consumed) != 2
        || consumed <= 0 || ent->d_name[consumed] != '\0')
      continue;
    if (jobid <= 0 || pid <= 0)
      continue;
    snprintf(procpath, sizeof(procpath), "/proc/%d", (int)pid);
    if (access(procpath, F_OK) != 0)
      gcg_v1_cleanup_group(ent->d_name);
  }
  closedir(dir);
#endif
}

void gpu_cgroups_restore_active(void) {
  size_t i;
  size_t n;

  if (!gcg_inited)
    gpu_cgroups_init();
  n = vec_size(&active_jobs);
  for (i = 0; i < n; i++) {
    struct Job *p = (struct Job *)vec_get(&active_jobs, i);
    if (p == NULL || p->pid <= 0)
      continue;
    if (p->state != RUNNING && p->state != PAUSE && p->state != ABNORMAL)
      continue;
#ifdef CGROUP_V2
    {
      char dir[512];
      snprintf(dir, sizeof(dir), LT_CGROUP_ROOT "/" CGROUP_PATTERN, p->jobid,
               (int)p->pid);
      if (gcg_v2_attach(p, dir) != 0)
        warning("GPU cgroup device filter: cannot restore policy for job %d",
                p->jobid);
    }
#else
    if (gcg_v1_attach(p) != 0)
      warning("GPU cgroup device filter: cannot restore v1 devices policy for "
              "job %d", p->jobid);
#endif
  }
}

#endif /* LT_GPU */
