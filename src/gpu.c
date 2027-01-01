/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Generic GPU resource layer: device table, request parsing, quota
    resolution, placement, lifecycle accounting and display helpers. The actual
    hardware access lives behind a vendor backend (gpu_nvidia.c).
*/
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "error.h"
#include "gpu.h"
#include "gpu_internal.h"
#include "jobs.h"
#include "user.h"
#include "vec.h"

#ifdef LT_GPU

#define GPU_GIB ((int64_t)1024 * 1024 * 1024)
#define GPU_MIB ((int64_t)1024 * 1024)

static struct GpuDevice gpu_devices[GPU_MAX_DEVICES];
static int gpu_device_cnt = 0;
static int gpu_initialized = 0;
static const struct GpuVendorOps *gpu_vendor = NULL;

/* ---- small helpers ----------------------------------------------------- */

static void set_err(char *err, size_t errsz, const char *fmt, ...) {
  va_list ap;

  if (err == NULL || errsz == 0)
    return;
  va_start(ap, fmt);
  vsnprintf(err, errsz, fmt, ap);
  va_end(ap);
}

static void trim_bounds(const char **ps, const char **pe) {
  const char *s = *ps;
  const char *e = *pe;

  for (;;) {
    while (s < e && isspace((unsigned char)*s))
      s++;
    while (e > s && isspace((unsigned char)e[-1]))
      e--;
    if (e - s >= 2 &&
        ((*s == '"' && e[-1] == '"') || (*s == '\'' && e[-1] == '\''))) {
      s++;
      e--;
      continue;
    }
    break;
  }
  *ps = s;
  *pe = e;
}

/* Parse a positive memory amount: integer or simple decimal with an optional
 * case-insensitive G/M suffix (G=GiB, M=MiB; bare number = bytes). */
static int parse_amount(const char *s, int64_t *bytes) {
  char buf[64];
  size_t len;
  size_t i;
  char *end;
  double val;
  double mult = 1.0;
  double scaled;
  int64_t result;

  if (s == NULL || bytes == NULL)
    return 0;
  len = strlen(s);
  while (len > 0 && isspace((unsigned char)s[0])) {
    s++;
    len--;
  }
  while (len > 0 && isspace((unsigned char)s[len - 1]))
    len--;
  if (len == 0 || len >= sizeof(buf))
    return 0;
  memcpy(buf, s, len);
  buf[len] = '\0';

  /* Reject signs, exponents and malformed decimals before calling strtod. */
  if (!isdigit((unsigned char)buf[0]))
    return 0;
  {
    size_t j = 0;
    while (isdigit((unsigned char)buf[j]))
      j++;
    if (buf[j] == '.') {
      size_t frac = 0;
      j++;
      while (isdigit((unsigned char)buf[j])) {
        j++;
        frac++;
      }
      if (frac == 0)
        return 0;
    }
    if (!isdigit((unsigned char)buf[0]) || buf[j] == '.')
      return 0;
  }
  errno = 0;
  val = strtod(buf, &end);
  if (end == buf || val <= 0.0 || val != val || errno == ERANGE)
    return 0;
  for (i = 0; buf + i < end; i++) {
    if (!isdigit((unsigned char)buf[i]) && buf[i] != '.')
      return 0;
  }

  if (*end != '\0') {
    char c = (char)tolower((unsigned char)*end);
    if (c == 'g')
      mult = (double)GPU_GIB;
    else if (c == 'm')
      mult = (double)GPU_MIB;
    else
      return 0;
    end++;
    /* Tolerate the common "GiB"/"GB"/"MiB"/"MB" spellings too. */
    if ((*end == 'i' || *end == 'I') && (end[1] == 'b' || end[1] == 'B'))
      end += 2;
    else if (*end == 'b' || *end == 'B')
      end++;
  }
  if (*end != '\0')
    return 0;

  scaled = val * mult;
  if (scaled < 1.0 || scaled > 9.0e18)
    return 0;
  result = (int64_t)(scaled + 0.5);
  if (result <= 0)
    return 0;
  *bytes = result;
  return 1;
}

static int parse_id_token(const char *s, const char *e, int *id) {
  long v = 0;
  const char *p;

  trim_bounds(&s, &e);
  if (s == e)
    return 0;
  for (p = s; p < e; p++) {
    if (!isdigit((unsigned char)*p))
      return 0;
    v = v * 10 + (*p - '0');
    if (v >= GPU_MAX_DEVICES)
      return 0;
  }
  *id = (int)v;
  return 1;
}

/* ---- public device/lifecycle API -------------------------------------- */

int gpu_build_enabled(void) { return 1; }

const struct GpuVendorOps *gpu_current_vendor(void) { return gpu_vendor; }

int gpu_vendor_query_apps(struct GpuVendorApp **apps, int *count) {
  if (gpu_vendor == NULL || gpu_vendor->query_apps == NULL ||
      apps == NULL || count == NULL)
    return -1;
  return gpu_vendor->query_apps(apps, count);
}

void gpu_vendor_free_apps(struct GpuVendorApp *apps) {
  if (gpu_vendor != NULL && gpu_vendor->free_apps != NULL)
    gpu_vendor->free_apps(apps);
  else
    free(apps);
}

void gpu_normalize_busid(const char *in, char *out, size_t outsz) {
  const char *s;
  const char *e;
  size_t pos = 0;

  if (out == NULL || outsz == 0)
    return;
  out[0] = '\0';
  if (in == NULL)
    return;
  s = in;
  e = in + strlen(in);
  trim_bounds(&s, &e);
  while (s < e && pos + 1 < outsz) {
    out[pos++] = (char)tolower((unsigned char)*s++);
  }
  out[pos] = '\0';
}

static int parse_configured_ids(const char *list, int *ids, int max,
                                int *count, char *err, size_t errsz) {
  const char *ls;
  const char *le;
  char buf[CONFIG_GPU_ID_MAX + 1];
  const char *p;
  int n = 0;
  int seen[GPU_MAX_DEVICES] = {0};

  *count = 0;
  if (list == NULL)
    return 0;
  ls = list;
  le = list + strlen(list);
  trim_bounds(&ls, &le);
  if ((size_t)(le - ls) >= sizeof(buf)) {
    set_err(err, errsz, "GPU_ID list is too long");
    return -1;
  }
  memcpy(buf, ls, (size_t)(le - ls));
  buf[le - ls] = '\0';
  if (buf[0] == '\0') {
    set_err(err, errsz, "empty GPU_ID list");
    return -1;
  }
  p = buf;
  for (;;) {
    const char *comma = strchr(p, ',');
    const char *tok_end = comma != NULL ? comma : p + strlen(p);
    const char *s = p;
    const char *e = tok_end;
    int id;

    trim_bounds(&s, &e);
    if (s == e) {
      set_err(err, errsz, "empty GPU_ID entry");
      return -1;
    }
    if (!parse_id_token(s, e, &id)) {
      set_err(err, errsz, "invalid GPU_ID entry '%.*s'", (int)(e - s), s);
      return -1;
    }
    if (seen[id]) {
      set_err(err, errsz, "duplicate GPU_ID %d", id);
      return -1;
    }
    if (n >= max) {
      set_err(err, errsz, "too many GPU_ID entries");
      return -1;
    }
    seen[id] = 1;
    ids[n++] = id;
    if (comma == NULL)
      break;
    p = comma + 1;
  }
  *count = n;
  return 0;
}

int gpu_init(void) {
  struct GpuDevice discovered[GPU_MAX_DEVICES];
  int ndisc = 0;
  const struct LtGpuConfig *cfg;

  if (gpu_initialized)
    return 0;

  memset(gpu_devices, 0, sizeof(gpu_devices));
  memset(discovered, 0, sizeof(discovered));
  gpu_device_cnt = 0;
  gpu_vendor = gpu_nvidia_ops();

  if (gpu_vendor->discover != NULL &&
      gpu_vendor->discover(discovered, GPU_MAX_DEVICES, &ndisc) != 0) {
    warning("GPU: device discovery failed; continuing without GPU support");
    ndisc = 0;
  }
  if (ndisc < 0)
    ndisc = 0;
  if (ndisc > GPU_MAX_DEVICES)
    ndisc = GPU_MAX_DEVICES;

  cfg = config_gpu();
  if (ndisc == 0) {
    warning("GPU: no GPU devices available; GPU requests will be rejected");
    gpu_device_cnt = 0;
  } else if (cfg != NULL && cfg->has_gpu_id_list &&
             cfg->gpu_id_list[0] != '\0') {
    int ids[GPU_MAX_DEVICES];
    int nids = 0;
    char err[160];
    int i, j;

    if (parse_configured_ids(cfg->gpu_id_list, ids, GPU_MAX_DEVICES, &nids,
                             err, sizeof(err)) != 0) {
      warning("GPU: invalid [GPU.config] GPU_ID: %s", err);
      return -1;
    }
    for (i = 0; i < nids; i++) {
      int found = -1;
      for (j = 0; j < ndisc; j++) {
        if (discovered[j].id == ids[i]) {
          found = j;
          break;
        }
      }
      if (found < 0) {
        warning("GPU: configured GPU_ID %d was not discovered by %s",
                ids[i], gpu_vendor->name ? gpu_vendor->name : "vendor");
        return -1;
      }
      gpu_devices[gpu_device_cnt] = discovered[found];
      gpu_devices[gpu_device_cnt].present = 1;
      gpu_devices[gpu_device_cnt].used_mem = 0;
      gpu_device_cnt++;
    }
  } else {
    int i;

    for (i = 0; i < ndisc; i++) {
      gpu_devices[gpu_device_cnt] = discovered[i];
      gpu_devices[gpu_device_cnt].present = 1;
      gpu_devices[gpu_device_cnt].used_mem = 0;
      gpu_device_cnt++;
    }
  }

  if (gpu_device_cnt > 0 && gpu_vendor->mps_ensure != NULL)
    gpu_vendor->mps_ensure();

  gpu_cgroups_init();
  gpu_initialized = 1;
  gpu_user_quota_load_all();
  return 0;
}

void gpu_shutdown(void) {
  gpu_monitor_stop();
  if (gpu_vendor != NULL && gpu_vendor->mps_shutdown != NULL)
    gpu_vendor->mps_shutdown();
  gpu_vendor = NULL;
  gpu_device_cnt = 0;
  gpu_initialized = 0;
}

int gpu_is_available(void) {
  return gpu_initialized && gpu_device_cnt > 0;
}

int gpu_device_count(void) { return gpu_device_cnt; }

const struct GpuDevice *gpu_device_by_id(int id) {
  int i;

  for (i = 0; i < gpu_device_cnt; i++) {
    if (gpu_devices[i].id == id)
      return &gpu_devices[i];
  }
  return NULL;
}

static struct GpuDevice *gpu_device_by_id_mut(int id) {
  int i;

  for (i = 0; i < gpu_device_cnt; i++) {
    if (gpu_devices[i].id == id)
      return &gpu_devices[i];
  }
  return NULL;
}

const struct GpuDevice *gpu_device_at(int index) {
  if (index < 0 || index >= gpu_device_cnt)
    return NULL;
  return &gpu_devices[index];
}

int gpu_device_index(int id) {
  int i;

  for (i = 0; i < gpu_device_cnt; i++) {
    if (gpu_devices[i].id == id)
      return i;
  }
  return -1;
}

/* ---- per-user GPU quotas ----------------------------------------------- */

void gpu_user_quota_load_one(struct User *u) {
  struct GpuJob tmp;
  char err[160];
  int64_t quotas[GPU_MAX_DEVICES];
  int i;

  if (u == NULL)
    return;
  for (i = 0; i < GPU_MAX_DEVICES; i++)
    quotas[i] = -1;
  if (!u->has_gpu_memory || u->gpu_memory[0] == '\0') {
    for (i = 0; i < GPU_MAX_DEVICES; i++)
      u->gpu_quota[i] = -1;
    return;
  }

  if (!gpu_parse_spec(u->gpu_memory, &tmp, err, sizeof(err))) {
    warning("GPU: user '%s' has invalid gpu_memory '%s': %s", u->name,
            u->gpu_memory, err);
    for (i = 0; i < GPU_MAX_DEVICES; i++)
      u->gpu_quota[i] = -1;
    return;
  }
  for (i = 0; i < tmp.req_count; i++) {
    if (tmp.req_id[i] < 0) {
      warning("GPU: user '%s' gpu_memory '%s' must use explicit GPU IDs",
              u->name, u->gpu_memory);
      for (i = 0; i < GPU_MAX_DEVICES; i++)
        u->gpu_quota[i] = -1;
      return;
    }
  }
  for (i = 0; i < tmp.req_count; i++) {
    int id = tmp.req_id[i];
    if (gpu_device_by_id(id) == NULL) {
      warning("GPU: user '%s' gpu_memory references unknown GPU %d; ignored",
              u->name, id);
      continue;
    }
    quotas[id] = tmp.req_mem[i];
  }
  for (i = 0; i < GPU_MAX_DEVICES; i++)
    u->gpu_quota[i] = quotas[i];
}

void gpu_user_quota_load_all(void) {
  size_t i;
  size_t n = vec_size(&users_vec);

  for (i = 0; i < n; i++) {
    struct User *u = (struct User *)vec_get(&users_vec, i);
    if (u != NULL)
      gpu_user_quota_load_one(u);
  }
}

int64_t gpu_user_quota_limit(const struct User *u, int gpu_id) {
  const struct GpuDevice *dev;

  if (gpu_id < 0 || gpu_id >= GPU_MAX_DEVICES)
    return 0;
  if (u != NULL && u->gpu_quota[gpu_id] > 0)
    return u->gpu_quota[gpu_id];
  dev = gpu_device_by_id(gpu_id);
  if (dev == NULL)
    return 0;
  return dev->total_mem;
}

/* ---- request parsing --------------------------------------------------- */

int gpu_parse_spec(const char *spec, struct GpuJob *out, char *err,
                   size_t errsz) {
  char *copy;
  const char *s;
  const char *e;
  const char *p;
  int count = 0;
  int seen[GPU_MAX_DEVICES];
  int ok = 1;

  if (err != NULL && errsz > 0)
    err[0] = '\0';
  if (out == NULL)
    return 0;
  memset(out, 0, sizeof(*out));
  memset(seen, 0, sizeof(seen));
  out->req_id[0] = -1;
  {
    int i;
    for (i = 0; i < GPU_MAX_DEVICES; i++)
      out->req_id[i] = -1;
  }
  if (spec == NULL) {
    set_err(err, errsz, "empty GPU request");
    return 0;
  }
  if (strlen(spec) >= GPU_SPEC_MAX) {
    set_err(err, errsz, "GPU spec too long (max %d bytes)",
            GPU_SPEC_MAX - 1);
    return 0;
  }

  copy = strdup(spec);
  if (copy == NULL) {
    set_err(err, errsz, "out of memory");
    return 0;
  }
  s = copy;
  e = copy + strlen(copy);
  trim_bounds(&s, &e);
  if (s == e) {
    set_err(err, errsz, "empty GPU request");
    free(copy);
    return 0;
  }
  snprintf(out->spec, sizeof(out->spec), "%s", spec);

  p = s;
  while (ok) {
    const char *comma = memchr(p, ',', (size_t)(e - p));
    const char *tok_end = comma != NULL ? comma : e;
    const char *ts = p;
    const char *te = tok_end;
    const char *eq;
    int id = -1;
    int64_t mem = 0;
    char mbuf[64];
    const char *ms;
    const char *me;

    trim_bounds(&ts, &te);
    if (ts == te) {
      set_err(err, errsz, "empty entry in GPU spec");
      ok = 0;
      break;
    }
    eq = memchr(ts, '=', (size_t)(te - ts));
    if (eq != NULL) {
      const char *ids = ts;
      const char *ide = eq;
      if (memchr(eq + 1, '=', (size_t)(te - (eq + 1))) != NULL) {
        set_err(err, errsz, "invalid GPU spec entry: multiple '='");
        ok = 0;
        break;
      }
      trim_bounds(&ids, &ide);
      if (!parse_id_token(ids, ide, &id)) {
        set_err(err, errsz, "invalid GPU ID '%.*s'", (int)(ide - ids), ids);
        ok = 0;
        break;
      }
      if (seen[id]) {
        set_err(err, errsz, "duplicate GPU ID %d", id);
        ok = 0;
        break;
      }
      seen[id] = 1;
    }
    ms = eq != NULL ? eq + 1 : ts;
    me = te;
    trim_bounds(&ms, &me);
    if (ms == me || (size_t)(me - ms) >= sizeof(mbuf)) {
      set_err(err, errsz, "invalid GPU memory amount '%.*s'",
              (int)(me - ms), ms);
      ok = 0;
      break;
    }
    memcpy(mbuf, ms, (size_t)(me - ms));
    mbuf[me - ms] = '\0';
    if (!parse_amount(mbuf, &mem)) {
      set_err(err, errsz, "invalid GPU memory amount '%s'", mbuf);
      ok = 0;
      break;
    }
    if (count >= GPU_MAX_DEVICES) {
      set_err(err, errsz, "too many GPUs requested (max %d)",
              GPU_MAX_DEVICES);
      ok = 0;
      break;
    }
    out->req_id[count] = id;
    out->req_mem[count] = mem;
    count++;
    if (comma == NULL)
      break;
    p = comma + 1;
  }
  free(copy);
  if (!ok || count == 0) {
    memset(out, 0, sizeof(*out));
    {
      int i;
      for (i = 0; i < GPU_MAX_DEVICES; i++)
        out->req_id[i] = -1;
    }
    return 0;
  }
  out->req_count = count;
  out->is_gpu = 1;
  return 1;
}

/* ---- placement --------------------------------------------------------- */

/* Fill out_id/out_mem in request order. use_usage=0 checks static capacity
 * (physical total + configured quota), use_usage=1 also subtracts current
 * device/user usage. Returns 1 when all requests can be placed on distinct
 * GPUs, 0 otherwise. */
static int gpu_place_request(const struct GpuJob *g, const struct User *u,
                             int use_usage, int out_id[GPU_MAX_DEVICES],
                             int64_t out_mem[GPU_MAX_DEVICES], char *err,
                             size_t errsz) {
  int64_t cap[GPU_MAX_DEVICES];
  int present[GPU_MAX_DEVICES];
  int used[GPU_MAX_DEVICES];
  int nconv;
  int i;
  int autos[GPU_MAX_DEVICES];
  int nautos = 0;

  if (g == NULL || g->req_count <= 0 || g->req_count > GPU_MAX_DEVICES) {
    set_err(err, errsz, "invalid GPU request");
    return 0;
  }
  for (i = 0; i < GPU_MAX_DEVICES; i++) {
    cap[i] = -1;
    present[i] = 0;
    used[i] = 0;
  }

  nconv = gpu_device_count();
  for (i = 0; i < nconv; i++) {
    const struct GpuDevice *dev = gpu_device_at(i);
    int64_t device_cap;
    int64_t quota;
    int64_t remain;

    if (dev == NULL || !dev->present || dev->id < 0 ||
        dev->id >= GPU_MAX_DEVICES)
      continue;
    quota = gpu_user_quota_limit(u, dev->id);
    if (use_usage) {
      int64_t free_mem = dev->total_mem - dev->used_mem;
      int64_t user_used = u != NULL ? u->gpu_used[dev->id] : 0;
      remain = quota - user_used;
      if (free_mem < 0)
        free_mem = 0;
      if (remain < 0)
        remain = 0;
      device_cap = free_mem < remain ? free_mem : remain;
    } else {
      device_cap = dev->total_mem < quota ? dev->total_mem : quota;
    }
    if (device_cap < 0)
      device_cap = 0;
    cap[dev->id] = device_cap;
    present[dev->id] = 1;
  }

  /* Explicit requests are fixed to their GPU. */
  for (i = 0; i < g->req_count; i++) {
    int id = g->req_id[i];
    int64_t need = g->req_mem[i];

    if (id == -1) {
      if (need <= 0) {
        set_err(err, errsz, "invalid GPU memory request");
        return 0;
      }
      autos[nautos++] = i;
      continue;
    }
    if (id < 0 || id >= GPU_MAX_DEVICES || !present[id]) {
      set_err(err, errsz, "GPU ID %d does not exist", id);
      return 0;
    }
    if (used[id]) {
      set_err(err, errsz, "GPU ID %d requested more than once", id);
      return 0;
    }
    if (need <= 0) {
      set_err(err, errsz, "invalid GPU memory request for GPU %d", id);
      return 0;
    }
    if (need > cap[id]) {
      if (!use_usage) {
        const struct GpuDevice *dev = gpu_device_by_id(id);
        int64_t quota = gpu_user_quota_limit(u, id);
        if (dev != NULL && need > dev->total_mem)
          set_err(err, errsz,
                  "requested memory on GPU %d exceeds its total memory",
                  id);
        else
          set_err(err, errsz,
                  "requested memory on GPU %d exceeds the user's GPU quota "
                  "(%lld bytes)", id, (long long)quota);
      } else {
        set_err(err, errsz, "GPU %d has insufficient free memory or quota",
                id);
      }
      return 0;
    }
    out_id[i] = id;
    out_mem[i] = need;
    used[id] = 1;
  }

  /* Auto requests: descending memory requirement, match each to the smallest
   * remaining device that fits (optimal for this threshold matching and keeps
   * larger devices free). */
  for (i = 1; i < nautos; i++) {
    int cur = autos[i];
    int j = i - 1;
    while (j >= 0 &&
           g->req_mem[autos[j]] < g->req_mem[cur]) {
      autos[j + 1] = autos[j];
      j--;
    }
    autos[j + 1] = cur;
  }
  for (i = 0; i < nautos; i++) {
    int req_i = autos[i];
    int64_t need = g->req_mem[req_i];
    int best = -1;
    int d;

    for (d = 0; d < nconv; d++) {
      const struct GpuDevice *dev = gpu_device_at(d);
      int id;
      if (dev == NULL || !dev->present || dev->id < 0 ||
          dev->id >= GPU_MAX_DEVICES)
        continue;
      id = dev->id;
      if (used[id] || cap[id] < need)
        continue;
      if (best < 0 || cap[id] < cap[best] ||
          (cap[id] == cap[best] && id < best))
        best = id;
    }
    if (best < 0) {
      if (err != NULL && errsz > 0 && err[0] == '\0')
        set_err(err, errsz, "no GPU can satisfy requested memory (%lld bytes)",
                (long long)need);
      return 0;
    }
    out_id[req_i] = best;
    out_mem[req_i] = need;
    used[best] = 1;
  }
  return 1;
}

int gpu_validate_request(const struct GpuJob *g, const struct User *u,
                         char *err, size_t errsz) {
  int present_count = 0;
  int i;
  int ids[GPU_MAX_DEVICES];
  int64_t mem[GPU_MAX_DEVICES];

  if (err != NULL && errsz > 0)
    err[0] = '\0';
  if (!gpu_is_available()) {
    set_err(err, errsz, "no GPU available");
    return 0;
  }
  if (g == NULL || g->req_count <= 0 || g->req_count > GPU_MAX_DEVICES) {
    set_err(err, errsz, "invalid GPU request");
    return 0;
  }
  for (i = 0; i < gpu_device_count(); i++) {
    const struct GpuDevice *dev = gpu_device_at(i);
    if (dev != NULL && dev->present)
      present_count++;
  }
  if (g->req_count > present_count) {
    set_err(err, errsz, "requested %d GPUs but only %d are available",
            g->req_count, present_count);
    return 0;
  }
  for (i = 0; i < g->req_count; i++) {
    if (g->req_id[i] < -1) {
      set_err(err, errsz, "invalid GPU ID %d", g->req_id[i]);
      return 0;
    }
    if (g->req_mem[i] <= 0) {
      set_err(err, errsz, "invalid GPU memory request");
      return 0;
    }
    if (g->req_id[i] >= 0) {
      const struct GpuDevice *dev = gpu_device_by_id(g->req_id[i]);
      int j;
      if (dev == NULL || !dev->present) {
        set_err(err, errsz, "GPU ID %d does not exist", g->req_id[i]);
        return 0;
      }
      for (j = 0; j < i; j++) {
        if (g->req_id[j] == g->req_id[i]) {
          set_err(err, errsz, "GPU ID %d requested more than once",
                  g->req_id[i]);
          return 0;
        }
      }
      if (g->req_mem[i] > dev->total_mem) {
        set_err(err, errsz,
                "requested memory on GPU %d exceeds its total memory",
                g->req_id[i]);
        return 0;
      }
      if (g->req_mem[i] > gpu_user_quota_limit(u, g->req_id[i])) {
        set_err(err, errsz,
                "requested memory on GPU %d exceeds the user's GPU quota",
                g->req_id[i]);
        return 0;
      }
    } else {
      /* Auto entry: at least one device must be able to hold it within
       * physical memory and the user's quota. */
      int d;
      int fits = 0;
      for (d = 0; d < gpu_device_count(); d++) {
        const struct GpuDevice *dev = gpu_device_at(d);
        if (dev == NULL || !dev->present)
          continue;
        if (g->req_mem[i] <= dev->total_mem &&
            g->req_mem[i] <= gpu_user_quota_limit(u, dev->id)) {
          fits = 1;
          break;
        }
      }
      if (!fits) {
        set_err(err, errsz,
                "requested GPU memory (%lld bytes) exceeds every available "
                "GPU's memory or the user's quota",
                (long long)g->req_mem[i]);
        return 0;
      }
    }
  }
  if (!gpu_place_request(g, u, 0, ids, mem, err, errsz))
    return 0;
  return 1;
}

int gpu_request_available(const struct GpuJob *g, const struct User *u) {
  int ids[GPU_MAX_DEVICES];
  int64_t mem[GPU_MAX_DEVICES];

  if (!gpu_is_available() || g == NULL)
    return 0;
  if (g->req_count <= 0 || g->req_count > GPU_MAX_DEVICES)
    return 0;
  return gpu_place_request(g, u, 1, ids, mem, NULL, 0);
}

/* ---- job lifecycle accounting ------------------------------------------ */

int gpu_job_allocate(struct Job *p, char *err, size_t errsz) {
  struct GpuJob *g;
  int ids[GPU_MAX_DEVICES];
  int64_t mem[GPU_MAX_DEVICES];
  char verr[160];
  int i;

  if (err != NULL && errsz > 0)
    err[0] = '\0';
  if (p == NULL || p->gpu == NULL || !p->gpu->is_gpu) {
    set_err(err, errsz, "not a GPU job");
    return -1;
  }
  g = p->gpu;
  if (g->accounted)
    return 1;
  if (!gpu_is_available()) {
    set_err(err, errsz, "no GPU available");
    return -1;
  }
  if (g->req_count <= 0 || g->req_count > GPU_MAX_DEVICES) {
    set_err(err, errsz, "GPU job has no parsed request");
    return -1;
  }
  if (!gpu_validate_request(g, p->user, verr, sizeof(verr))) {
    set_err(err, errsz, "%s", verr);
    return -1;
  }
  if (!gpu_place_request(g, p->user, 1, ids, mem, NULL, 0))
    return 0; /* currently not schedulable; job stays QUEUED */

  /* Commit atomically: placement succeeded for every requested GPU. */
  for (i = 0; i < GPU_MAX_DEVICES; i++) {
    g->gpu_id[i] = 0;
    g->assigned_req_mem[i] = 0;
    g->alloc_mem[i] = 0;
    g->cur_used[i] = 0;
    g->max_used[i] = 0;
  }
  g->assigned_count = g->req_count;
  g->over_flag = 0;
  g->kill_pending = 0;
  for (i = 0; i < g->req_count; i++) {
    struct GpuDevice *dev;
    int id = ids[i];
    int64_t need = mem[i];

    g->gpu_id[i] = id;
    g->assigned_req_mem[i] = need;
    g->alloc_mem[i] = need;
    dev = gpu_device_by_id_mut(id);
    if (dev != NULL)
      dev->used_mem += need;
    if (p->user != NULL)
      p->user->gpu_used[id] += need;
  }
  g->accounted = 1;
  gpu_db_upsert(p);
  return 1;
}

void gpu_job_release(struct Job *p) {
  struct GpuJob *g;
  int i;

  if (p == NULL || p->gpu == NULL || !p->gpu->accounted)
    return;
  g = p->gpu;
  for (i = 0; i < g->assigned_count && i < GPU_MAX_DEVICES; i++) {
    int id = g->gpu_id[i];
    int64_t amount = g->alloc_mem[i];
    struct GpuDevice *dev;

    if (id < 0 || id >= GPU_MAX_DEVICES)
      continue;
    if (amount < 0)
      amount = 0;
    dev = gpu_device_by_id_mut(id);
    if (dev != NULL) {
      dev->used_mem -= amount;
      if (dev->used_mem < 0)
        dev->used_mem = 0;
    }
    if (p->user != NULL) {
      p->user->gpu_used[id] -= amount;
      if (p->user->gpu_used[id] < 0)
        p->user->gpu_used[id] = 0;
    }
  }
  g->accounted = 0;
  gpu_db_upsert(p);
}

int gpu_job_restore(struct Job *p) {
  struct GpuJob *g;
  int i;

  if (p == NULL || p->gpu == NULL || !p->gpu->is_gpu)
    return 0;
  g = p->gpu;
  if (g->assigned_count <= 0)
    return 0;
  if (g->accounted) {
    gpu_db_upsert(p);
    return 1;
  }
  for (i = 0; i < g->assigned_count && i < GPU_MAX_DEVICES; i++) {
    int id = g->gpu_id[i];
    if (id < 0 || id >= GPU_MAX_DEVICES || gpu_device_by_id(id) == NULL) {
      warning("GPU: cannot restore job %d: unknown GPU id %d", p->jobid, id);
      return 0;
    }
  }
  for (i = 0; i < g->assigned_count && i < GPU_MAX_DEVICES; i++) {
    int id = g->gpu_id[i];
    int64_t amount = g->alloc_mem[i];
    struct GpuDevice *dev = gpu_device_by_id_mut(id);

    if (amount <= 0)
      amount = g->assigned_req_mem[i];
    if (amount < 0)
      amount = 0;
    if (g->alloc_mem[i] <= 0)
      g->alloc_mem[i] = amount;
    if (dev != NULL)
      dev->used_mem += amount;
    if (p->user != NULL)
      p->user->gpu_used[id] += amount;
  }
  g->accounted = 1;
  gpu_db_upsert(p);
  return 1;
}

void gpu_job_free(struct Job *p) {
  if (p == NULL)
    return;
  if (p->gpu != NULL) {
    if (p->gpu->accounted)
      gpu_job_release(p);
    gpu_db_delete(p->jobid);
    free(p->gpu);
    p->gpu = NULL;
  } else {
    gpu_db_delete(p->jobid);
  }
}

int gpu_charge_extra(struct Job *p, int assign_idx, int64_t extra) {
  struct GpuJob *g;
  struct GpuDevice *dev;
  int id;

  if (p == NULL || p->gpu == NULL || !p->gpu->is_gpu || extra <= 0)
    return 0;
  g = p->gpu;
  if (assign_idx < 0 || assign_idx >= g->assigned_count ||
      assign_idx >= GPU_MAX_DEVICES)
    return 0;
  id = g->gpu_id[assign_idx];
  if (id < 0 || id >= GPU_MAX_DEVICES)
    return 0;
  dev = gpu_device_by_id_mut(id);
  if (dev == NULL)
    return 0;
  g->alloc_mem[assign_idx] += extra;
  dev->used_mem += extra;
  if (p->user != NULL)
    p->user->gpu_used[id] += extra;
  return 1;
}

/* ---- job environment --------------------------------------------------- */

static void fmt_pinned_size(int64_t bytes, char *out, size_t outsz) {
  if (bytes > 0 && bytes % GPU_GIB == 0)
    snprintf(out, outsz, "%lldG", (long long)(bytes / GPU_GIB));
  else {
    int64_t mib = bytes <= 0 ? 0 : (bytes + GPU_MIB - 1) / GPU_MIB;
    snprintf(out, outsz, "%lldM", (long long)mib);
  }
}

char *gpu_job_format_env(const struct Job *p, int *len) {
  const struct GpuJob *g;
  size_t cap;
  char *buf;
  size_t pos = 0;
  int n;
  int i;
  int w;

  if (len != NULL)
    *len = 0;
  if (p == NULL || p->gpu == NULL || !p->gpu->is_gpu)
    return NULL;
  g = p->gpu;
  n = g->assigned_count;
  if (n <= 0)
    return NULL;
  if (n > GPU_MAX_DEVICES)
    n = GPU_MAX_DEVICES;
  cap = 1024 + (size_t)n * 64;
  buf = (char *)malloc(cap);
  if (buf == NULL)
    return NULL;

#define GPU_ENV_APPEND(...)                                                   \
  do {                                                                        \
    if (pos < cap) {                                                          \
      w = snprintf(buf + pos, cap - pos, __VA_ARGS__);                        \
      if (w > 0) {                                                            \
        if ((size_t)w >= cap - pos)                                           \
          pos = cap - 1;                                                      \
        else                                                                  \
          pos += (size_t)w;                                                   \
      }                                                                       \
    }                                                                         \
  } while (0)

  GPU_ENV_APPEND("CUDA_VISIBLE_DEVICES=");
  for (i = 0; i < n; i++) {
    GPU_ENV_APPEND("%s%d", i ? "," : "", g->gpu_id[i]);
  }
  GPU_ENV_APPEND("\n");
  GPU_ENV_APPEND("CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=");
  for (i = 0; i < n; i++) {
    char sz[32];
    fmt_pinned_size(g->assigned_req_mem[i], sz, sizeof(sz));
    GPU_ENV_APPEND("%s%d=%s", i ? "," : "", g->gpu_id[i], sz);
  }
  GPU_ENV_APPEND("\n");
  /* Point CUDA at the shared LocalTasker MPS server only when it is actually
   * running. Setting CUDA_MPS_PIPE_DIRECTORY without a live MPS server makes
   * native CUDA clients fail to connect; when MPS tooling is unavailable we
   * degrade to direct CUDA (the monitor still enforces memory policy). */
  if (gpu_mps_is_active()) {
    GPU_ENV_APPEND("CUDA_MPS_PIPE_DIRECTORY=%s\n", GPU_MPS_PIPE_DIR);
    GPU_ENV_APPEND("CUDA_MPS_LOG_DIRECTORY=%s\n", GPU_MPS_LOG_DIR);
  }
#undef GPU_ENV_APPEND

  buf[pos] = '\0';
  if (len != NULL)
    *len = (int)pos + 1;
  return buf;
}

/* ---- display helpers --------------------------------------------------- */

static int gpu_pct(int64_t used, int64_t total) {
  double pct;

  if (total <= 0 || used <= 0)
    return 0;
  pct = (double)used * 100.0 / (double)total;
  if (pct > 99.0)
    pct = 99.0;
  if (pct < 0.0)
    pct = 0.0;
  /* Any non-zero allocation/usage must show as at least 1%, otherwise a
   * running small job (e.g. 64 MiB on an 8 GiB card) would misleadingly show
   * [0%] just like an idle GPU. */
  if (used > 0 && pct < 1.0)
    return 1;
  return (int)pct;
}

/* Shared bytes formatter: chooses GiB for exact multiples above 1 GiB,
 * otherwise rounds up to MiB. compact removes the space before the unit. */
static void gpu_fmt_bytes(int64_t bytes, char *out, size_t outsz, int compact) {
  const char *sep = compact ? "" : " ";

  if (bytes < 0)
    bytes = 0;
  if (bytes > GPU_GIB && bytes % GPU_GIB == 0)
    snprintf(out, outsz, "%lld%sGiB", (long long)(bytes / GPU_GIB), sep);
  else {
    int64_t mib = (bytes + GPU_MIB - 1) / GPU_MIB;
    snprintf(out, outsz, "%lld%sMiB", (long long)mib, sep);
  }
}

struct GpuStr {
  char *buf;
  size_t len;
  size_t cap;
};

static int gsb_init(struct GpuStr *sb, size_t initial) {
  sb->buf = (char *)malloc(initial);
  if (sb->buf == NULL) {
    sb->len = 0;
    sb->cap = 0;
    return 0;
  }
  sb->buf[0] = '\0';
  sb->len = 0;
  sb->cap = initial;
  return 1;
}

static void gsb_printf(struct GpuStr *sb, const char *fmt, ...) {
  va_list ap;
  int need;
  size_t avail;

  if (sb->buf == NULL)
    return;
  va_start(ap, fmt);
  avail = sb->cap - sb->len;
  need = vsnprintf(sb->buf + sb->len, avail, fmt, ap);
  va_end(ap);
  if (need < 0)
    return;
  if ((size_t)need >= avail) {
    size_t ncap = sb->cap + (size_t)need + 64;
    char *nbuf = (char *)realloc(sb->buf, ncap);
    if (nbuf == NULL)
      return;
    sb->buf = nbuf;
    sb->cap = ncap;
    va_start(ap, fmt);
    vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
  }
  sb->len += strlen(sb->buf + sb->len);
}

int gpu_format_status(char *buf, size_t size) {
  size_t pos = 0;
  int i;
  int any = 0;
  int w;

  if (buf == NULL || size == 0)
    return 0;
  buf[0] = '\0';
  for (i = 0; i < gpu_device_cnt; i++) {
    if (gpu_devices[i].present) {
      any = 1;
      break;
    }
  }
  if (!any)
    return 0;
  w = snprintf(buf, size, "GPU:");
  if (w < 0)
    return 1;
  pos = (size_t)w < size ? (size_t)w : size - 1;
  for (i = 0; i < gpu_device_cnt; i++) {
    const struct GpuDevice *dev = &gpu_devices[i];
    int pct;
    if (!dev->present)
      continue;
    pct = gpu_pct(dev->used_mem, dev->total_mem);
    if (pos < size - 1) {
      w = snprintf(buf + pos, size - pos, " [%d%%]", pct);
      if (w > 0) {
        if ((size_t)w >= size - pos)
          pos = size - 1;
        else
          pos += (size_t)w;
      }
    }
  }
  buf[pos] = '\0';
  return 1;
}

char *gpu_format_detail(void) {
  struct GpuStr sb;
  int i;
  int any = 0;

  for (i = 0; i < gpu_device_cnt; i++) {
    if (gpu_devices[i].present) {
      any = 1;
      break;
    }
  }
  if (!any)
    return NULL;
  if (!gsb_init(&sb, 512))
    return NULL;
  for (i = 0; i < gpu_device_cnt; i++) {
    const struct GpuDevice *dev = &gpu_devices[i];
    char total[48];
    char used[48];
    int pct;

    if (!dev->present)
      continue;
    gpu_fmt_bytes(dev->total_mem, total, sizeof(total), 0);
    gpu_fmt_bytes(dev->used_mem, used, sizeof(used), 0);
    pct = gpu_pct(dev->used_mem, dev->total_mem);
    gsb_printf(&sb, "GPU %d: %s | Total: %s | Used: %s | Usage: %d%%\n",
               dev->id, dev->type[0] ? dev->type : "GPU", total, used, pct);
  }
  if (sb.buf == NULL)
    return NULL;
  return sb.buf;
}

char *gpu_format_job_info(const struct Job *p) {
  const struct GpuJob *g;
  struct GpuStr sb;
  int n;
  int i;
  int any_over;

  if (p == NULL || p->gpu == NULL || !p->gpu->is_gpu)
    return NULL;
  g = p->gpu;
  n = g->assigned_count;
  if (n < 0)
    n = 0;
  if (n > GPU_MAX_DEVICES)
    n = GPU_MAX_DEVICES;
  any_over = g->over_flag;
  if (!any_over) {
    for (i = 0; i < n; i++) {
      if (g->max_used[i] > g->assigned_req_mem[i]) {
        any_over = 1;
        break;
      }
    }
  }
  if (!gsb_init(&sb, 256))
    return NULL;
  gsb_printf(&sb, "GPU(s):");
  if (n == 0)
    gsb_printf(&sb, " none");
  for (i = 0; i < n; i++) {
    char m[32];
    gpu_fmt_bytes(g->assigned_req_mem[i], m, sizeof(m), 1);
    gsb_printf(&sb, "%s%d=%s", i ? "," : " ", g->gpu_id[i], m);
  }
  gsb_printf(&sb, "  GPU used max:");
  if (n == 0)
    gsb_printf(&sb, " none");
  for (i = 0; i < n; i++) {
    char m[32];
    gpu_fmt_bytes(g->max_used[i], m, sizeof(m), 1);
    gsb_printf(&sb, "%s%d=%s", i ? "," : " ", g->gpu_id[i], m);
  }
  gsb_printf(&sb, "  GPU cur:");
  if (n == 0)
    gsb_printf(&sb, " none");
  for (i = 0; i < n; i++) {
    char m[32];
    gpu_fmt_bytes(g->cur_used[i], m, sizeof(m), 1);
    gsb_printf(&sb, "%s%d=%s", i ? "," : " ", g->gpu_id[i], m);
  }
  gsb_printf(&sb, "  GPU over: %s\n", any_over ? "yes" : "no");
  return sb.buf;
}

#endif /* LT_GPU */
