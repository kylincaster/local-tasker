/*
    LocalTasker GPU test probe (used by tools/gpu-root-selftest.sh).

    No CUDA headers or nvcc are required: the CUDA driver API is loaded with
    dlopen() at runtime (libcuda.so.1). Modes:

      gpu_probe open <device-path>
          Try to open a device character node O_RDWR (non-blocking).
          Exit 0 = allowed, 2 = denied by cgroup (EPERM/EACCES), 3 = other.

      gpu_probe cuda <memory_mib> <hold_seconds>
          cuInit(), enumerate visible devices (CUDA_VISIBLE_DEVICES), print
          each device name, allocate <memory_mib> MiB, optionally touch it,
          hold for <hold_seconds> (so the server monitor can sample), then
          free. Prints "CUDA_OK ..." or "CUDA_FAIL ...". Exit 0/1.

    This is a standalone test helper, not part of the LocalTasker binaries.
*/
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext;
typedef uint64_t CUdeviceptr;
typedef unsigned long long CUdeviceptr_t;

static void *load_cuda(void) {
  const char *names[] = {"libcuda.so.1", "/usr/lib/wsl/lib/libcuda.so.1",
                         "/usr/lib/x86_64-linux-gnu/libcuda.so.1",
                         "libcuda.so", NULL};
  int i;

  for (i = 0; names[i] != NULL; i++) {
    void *h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (h != NULL) {
      printf("libcuda=%s\n", names[i]);
      return h;
    }
  }
  return NULL;
}

static void *sym(void *h, const char *a, const char *b) {
  void *p = dlsym(h, a);
  if (p == NULL && b != NULL)
    p = dlsym(h, b);
  return p;
}

static int mode_open(const char *path) {
  int fd;

  errno = 0;
  fd = open(path, O_RDWR | O_NONBLOCK);
  if (fd >= 0) {
    close(fd);
    printf("open %s: ALLOWED\n", path);
    return 0;
  }
  if (errno == EPERM || errno == EACCES) {
    printf("open %s: DENIED errno=%d (%s)\n", path, errno, strerror(errno));
    return 2;
  }
  printf("open %s: ERROR errno=%d (%s)\n", path, errno, strerror(errno));
  return 3;
}

static int mode_cuda(int memory_mib, int hold_seconds) {
  typedef CUresult (*fn_cuInit)(unsigned int);
  typedef CUresult (*fn_cuDeviceGetCount)(int *);
  typedef CUresult (*fn_cuDeviceGet)(CUdevice *, int);
  typedef CUresult (*fn_cuDeviceGetName)(char *, int, CUdevice);
  typedef CUresult (*fn_cuCtxCreate)(CUcontext *, unsigned int, CUdevice);
  typedef CUresult (*fn_cuMemAlloc)(CUdeviceptr_t *, size_t);
  typedef CUresult (*fn_cuMemFree)(CUdeviceptr_t);
  typedef CUresult (*fn_cuCtxDestroy)(CUcontext);
  typedef CUresult (*fn_cuMemsetD8)(CUdeviceptr_t, unsigned char, size_t);
  void *h = load_cuda();
  CUresult rc;
  int count = 0;
  int i;
  CUcontext ctx = NULL;
  CUdeviceptr_t mem = 0;
  int mem_ok = 0;
  int dev = 0;

  if (h == NULL) {
    printf("CUDA_FAIL dlopen libcuda errno=%d (%s)\n", errno,
           strerror(errno));
    return 1;
  }
  fn_cuInit init = (fn_cuInit)sym(h, "cuInit", NULL);
  fn_cuDeviceGetCount get_count =
      (fn_cuDeviceGetCount)sym(h, "cuDeviceGetCount", NULL);
  fn_cuDeviceGet get_dev = (fn_cuDeviceGet)sym(h, "cuDeviceGet", NULL);
  fn_cuDeviceGetName get_name =
      (fn_cuDeviceGetName)sym(h, "cuDeviceGetName", NULL);
  fn_cuCtxCreate ctx_create =
      (fn_cuCtxCreate)sym(h, "cuCtxCreate_v2", "cuCtxCreate");
  fn_cuMemAlloc mem_alloc =
      (fn_cuMemAlloc)sym(h, "cuMemAlloc_v2", "cuMemAlloc");
  fn_cuMemFree mem_free = (fn_cuMemFree)sym(h, "cuMemFree_v2", "cuMemFree");
  fn_cuCtxDestroy ctx_destroy =
      (fn_cuCtxDestroy)sym(h, "cuCtxDestroy_v2", "cuCtxDestroy");
  fn_cuMemsetD8 memset8 =
      (fn_cuMemsetD8)sym(h, "cuMemsetD8_v2", "cuMemsetD8");

  if (init == NULL || get_count == NULL || get_dev == NULL ||
      ctx_create == NULL || mem_alloc == NULL || mem_free == NULL ||
      ctx_destroy == NULL) {
    printf("CUDA_FAIL missing driver symbols\n");
    return 1;
  }
  rc = init(0);
  if (rc != 0) {
    printf("CUDA_FAIL cuInit rc=%d devices=0\n", (int)rc);
    return 1;
  }
  rc = get_count(&count);
  if (rc != 0 || count <= 0) {
    printf("CUDA_FAIL cuDeviceGetCount rc=%d count=%d\n", (int)rc, count);
    return 1;
  }
  printf("CUDA devices=%d CUDA_VISIBLE_DEVICES=%s "
         "CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=%s\n",
         count,
         getenv("CUDA_VISIBLE_DEVICES") ? getenv("CUDA_VISIBLE_DEVICES") : "",
         getenv("CUDA_MPS_PINNED_DEVICE_MEM_LIMIT")
             ? getenv("CUDA_MPS_PINNED_DEVICE_MEM_LIMIT")
             : "");
  for (i = 0; i < count; i++) {
    char name[256] = "";
    rc = get_dev(&dev, i);
    if (rc == 0 && get_name != NULL) {
      rc = get_name(name, (int)sizeof(name), dev);
      if (rc != 0)
        strcpy(name, "(name-failed)");
    }
    printf("  device %d: %s\n", i, name);
  }
  rc = get_dev(&dev, 0);
  if (rc != 0) {
    printf("CUDA_FAIL cuDeviceGet rc=%d\n", (int)rc);
    return 1;
  }
  rc = ctx_create(&ctx, 0, dev);
  if (rc != 0) {
    printf("CUDA_FAIL cuCtxCreate rc=%d\n", (int)rc);
    return 1;
  }
  if (memory_mib > 0) {
    size_t bytes = (size_t)memory_mib * 1024ULL * 1024ULL;
    rc = mem_alloc(&mem, bytes);
    if (rc != 0) {
      printf("CUDA_FAIL cuMemAlloc %d MiB rc=%d\n", memory_mib, (int)rc);
      ctx_destroy(ctx);
      return 1;
    }
    mem_ok = 1;
    if (memset8 != NULL)
      (void)memset8(mem, 0x5a, bytes);
    printf("CUDA_ALLOC %d MiB\n", memory_mib);
    fflush(stdout);
  }
  if (hold_seconds > 0)
    sleep((unsigned int)hold_seconds);
  if (mem_ok)
    mem_free(mem);
  ctx_destroy(ctx);
  dlclose(h);
  printf("CUDA_OK devices=%d alloc_mib=%d\n", count, memory_mib);
  return 0;
}

int main(int argc, char **argv) {
  if (argc >= 3 && strcmp(argv[1], "open") == 0)
    return mode_open(argv[2]);
  if (argc >= 4 && strcmp(argv[1], "cuda") == 0)
    return mode_cuda(atoi(argv[2]), atoi(argv[3]));
  fprintf(stderr,
          "usage: %s open <device> | %s cuda <mib> <hold-seconds>\n",
          argv[0], argv[0]);
  return 64;
}
