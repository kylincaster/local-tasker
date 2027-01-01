/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    SQLite persistence for GPU jobs, kept in a separate GpuJobs table so the
    CPU Jobs/Finished tables stay untouched. Only the main thread (or startup
    initialization) calls these functions.
*/
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

#include "error.h"
#include "gpu.h"
#include "jobs.h"

#ifdef LT_GPU

extern sqlite3 *db;

#define GPU_CSV_BUF (GPU_MAX_DEVICES * 24 + 32)

static void csv_join_i64(const int64_t *vals, int n, char *out,
                         size_t outsz) {
  size_t pos = 0;
  int i;

  if (outsz == 0)
    return;
  out[0] = '\0';
  if (n < 0)
    n = 0;
  if (n > GPU_MAX_DEVICES)
    n = GPU_MAX_DEVICES;
  for (i = 0; i < n; i++) {
    int w = snprintf(out + pos, outsz - pos, "%s%lld", i ? "," : "",
                     (long long)vals[i]);
    if (w < 0 || (size_t)w >= outsz - pos) {
      if (pos < outsz)
        out[pos] = '\0';
      break;
    }
    pos += (size_t)w;
  }
}

static void csv_join_ids(const int *vals, int n, char *out, size_t outsz) {
  size_t pos = 0;
  int i;

  if (outsz == 0)
    return;
  out[0] = '\0';
  if (n < 0)
    n = 0;
  if (n > GPU_MAX_DEVICES)
    n = GPU_MAX_DEVICES;
  for (i = 0; i < n; i++) {
    int w = snprintf(out + pos, outsz - pos, "%s%d", i ? "," : "", vals[i]);
    if (w < 0 || (size_t)w >= outsz - pos) {
      if (pos < outsz)
        out[pos] = '\0';
      break;
    }
    pos += (size_t)w;
  }
}

/* Parse a CSV of decimal integers into out[0..max-1]. Returns the number of
 * values read. Empty/NULL input yields 0. */
static int csv_parse_i64(const char *text, int64_t *out, int max) {
  char *copy;
  char *p;
  int n = 0;

  if (text == NULL || *text == '\0' || max <= 0)
    return 0;
  copy = strdup(text);
  if (copy == NULL)
    return 0;
  p = copy;
  for (;;) {
    char *comma = strchr(p, ',');
    char *s = p;
    char *e;
    char *end;
    long long v;

    if (comma != NULL)
      *comma = '\0';
    e = s + strlen(s);
    while (s < e && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n'))
      s++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                     e[-1] == '\n'))
      e--;
    *e = '\0';
    if (s != e) {
      errno = 0;
      v = strtoll(s, &end, 10);
      if (errno == 0 && end != s && *end == '\0' && n < max)
        out[n++] = (int64_t)v;
    }
    if (comma == NULL)
      break;
    p = comma + 1;
  }
  free(copy);
  return n;
}

int gpu_db_init(void) {
  static const char *sql =
      "CREATE TABLE IF NOT EXISTS GpuJobs("
      "jobid INT PRIMARY KEY NOT NULL, "
      "state INT NOT NULL DEFAULT 0, "
      "spec TEXT NOT NULL DEFAULT '', "
      "gpu_ids TEXT NOT NULL DEFAULT '', "
      "gpu_req_mem TEXT NOT NULL DEFAULT '', "
      "gpu_alloc_mem TEXT NOT NULL DEFAULT '', "
      "gpu_max_mem TEXT NOT NULL DEFAULT '', "
      "over_flag INT NOT NULL DEFAULT 0)";
  char *errmsg = NULL;
  int rc;

  if (db == NULL) {
    warning("GPU: cannot initialize GpuJobs table: database not open");
    return -1;
  }
  rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
  if (rc != SQLITE_OK) {
    warning("GPU: cannot create GpuJobs table: %s",
            errmsg != NULL ? errmsg : sqlite3_errmsg(db));
    sqlite3_free(errmsg);
    return -1;
  }
  /* Crash recovery: a crash between writing a GPU row and inserting the job
   * row into Jobs can leave a row that belongs to no active/finished job. Drop
   * such orphans before any client can reuse a job ID, otherwise a later CPU
   * job with the same ID would look like a GPU job after a restart. */
  {
    const char *cleanup =
        "DELETE FROM GpuJobs WHERE jobid NOT IN (SELECT jobid FROM Jobs) "
        "AND jobid NOT IN (SELECT jobid FROM Finished)";
    char *cerr = NULL;
    if (sqlite3_exec(db, cleanup, NULL, NULL, &cerr) != SQLITE_OK) {
      warning("GPU: cannot clean orphan GpuJobs rows: %s",
              cerr != NULL ? cerr : sqlite3_errmsg(db));
      sqlite3_free(cerr);
    }
  }
  return 0;
}

int gpu_db_upsert(const struct Job *p) {
  struct GpuJob *g;
  char ids_buf[GPU_CSV_BUF];
  char req_buf[GPU_CSV_BUF];
  char alloc_buf[GPU_CSV_BUF];
  char max_buf[GPU_CSV_BUF];
  sqlite3_stmt *stmt = NULL;
  static const char *sql =
      "INSERT OR REPLACE INTO GpuJobs("
      "jobid, state, spec, gpu_ids, gpu_req_mem, gpu_alloc_mem, gpu_max_mem, "
      "over_flag) VALUES(?, ?, ?, ?, ?, ?, ?, ?)";
  int rc;
  int n;

  if (p == NULL || p->gpu == NULL || !p->gpu->is_gpu)
    return 0;
  if (db == NULL)
    return -1;
  g = p->gpu;
  n = g->assigned_count;
  if (n < 0)
    n = 0;
  if (n > GPU_MAX_DEVICES)
    n = GPU_MAX_DEVICES;

  csv_join_ids(g->gpu_id, n, ids_buf, sizeof(ids_buf));
  csv_join_i64(g->assigned_req_mem, n, req_buf, sizeof(req_buf));
  csv_join_i64(g->alloc_mem, n, alloc_buf, sizeof(alloc_buf));
  csv_join_i64(g->max_used, n, max_buf, sizeof(max_buf));

  rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    warning("GPU: gpu_db_upsert prepare failed: %s", sqlite3_errmsg(db));
    return -1;
  }
  sqlite3_bind_int(stmt, 1, p->jobid);
  sqlite3_bind_int(stmt, 2, (int)p->state);
  sqlite3_bind_text(stmt, 3, g->spec,
                    (int)strnlen(g->spec, sizeof(g->spec)), SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, ids_buf, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 5, req_buf, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 6, alloc_buf, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 7, max_buf, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt, 8, g->over_flag ? 1 : 0);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_DONE) {
    warning("GPU: gpu_db_upsert step failed: %s", sqlite3_errmsg(db));
    sqlite3_finalize(stmt);
    return -1;
  }
  sqlite3_finalize(stmt);
  return 0;
}

int gpu_db_delete(int jobid) {
  sqlite3_stmt *stmt = NULL;
  static const char *sql = "DELETE FROM GpuJobs WHERE jobid=?";
  int rc;

  if (db == NULL)
    return -1;
  rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    warning("GPU: gpu_db_delete prepare failed: %s", sqlite3_errmsg(db));
    return -1;
  }
  sqlite3_bind_int(stmt, 1, jobid);
  rc = sqlite3_step(stmt);
  if (rc != SQLITE_DONE) {
    warning("GPU: gpu_db_delete step failed: %s", sqlite3_errmsg(db));
    sqlite3_finalize(stmt);
    return -1;
  }
  sqlite3_finalize(stmt);
  return 0;
}

int gpu_db_load(struct Job *p) {
  sqlite3_stmt *stmt = NULL;
  static const char *sql =
      "SELECT state, spec, gpu_ids, gpu_req_mem, gpu_alloc_mem, gpu_max_mem, "
      "over_flag FROM GpuJobs WHERE jobid=?";
  struct GpuJob *g;
  int rc;
  int i;

  if (p == NULL)
    return -1;
  if (db == NULL)
    return -1;
  rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    warning("GPU: gpu_db_load prepare failed: %s", sqlite3_errmsg(db));
    return -1;
  }
  sqlite3_bind_int(stmt, 1, p->jobid);
  rc = sqlite3_step(stmt);
  if (rc == SQLITE_DONE) {
    sqlite3_finalize(stmt);
    return 0;
  }
  if (rc != SQLITE_ROW) {
    warning("GPU: gpu_db_load step failed: %s", sqlite3_errmsg(db));
    sqlite3_finalize(stmt);
    return -1;
  }

  if (p->gpu == NULL) {
    p->gpu = (struct GpuJob *)calloc(1, sizeof(struct GpuJob));
    if (p->gpu == NULL) {
      sqlite3_finalize(stmt);
      return -1;
    }
    for (i = 0; i < GPU_MAX_DEVICES; i++)
      p->gpu->req_id[i] = -1;
  }
  g = p->gpu;
  g->is_gpu = 1;
  (void)sqlite3_column_int(stmt, 0); /* Job state is authoritative in Jobs */

  {
    const unsigned char *spec = sqlite3_column_text(stmt, 1);
    if (spec != NULL && spec[0] != '\0') {
      snprintf(g->spec, sizeof(g->spec), "%s", (const char *)spec);
    }
    if (g->spec[0] != '\0' && g->req_count == 0) {
      struct GpuJob parsed;
      char perr[160];
      if (gpu_parse_spec(g->spec, &parsed, perr, sizeof(perr))) {
        g->req_count = parsed.req_count;
        for (i = 0; i < GPU_MAX_DEVICES; i++) {
          g->req_id[i] = parsed.req_id[i];
          g->req_mem[i] = parsed.req_mem[i];
        }
        snprintf(g->spec, sizeof(g->spec), "%s", parsed.spec);
      } else {
        warning("GPU: ignoring unparsable restored spec for job %d: %s",
                p->jobid, perr);
      }
    }
  }

  {
    const unsigned char *ids_t = sqlite3_column_text(stmt, 2);
    const unsigned char *req_t = sqlite3_column_text(stmt, 3);
    const unsigned char *alloc_t = sqlite3_column_text(stmt, 4);
    const unsigned char *max_t = sqlite3_column_text(stmt, 5);
    int64_t tmp[GPU_MAX_DEVICES];
    int nids;

    nids = csv_parse_i64(ids_t != NULL ? (const char *)ids_t : "",
                         tmp, GPU_MAX_DEVICES);

    for (i = 0; i < GPU_MAX_DEVICES; i++) {
      g->gpu_id[i] = 0;
      g->assigned_req_mem[i] = 0;
      g->alloc_mem[i] = 0;
      g->cur_used[i] = 0;
      g->max_used[i] = 0;
    }
    if (nids > GPU_MAX_DEVICES)
      nids = GPU_MAX_DEVICES;
    g->assigned_count = nids;
    for (i = 0; i < nids; i++)
      g->gpu_id[i] = (int)tmp[i];
    (void)csv_parse_i64(req_t != NULL ? (const char *)req_t : "",
                        g->assigned_req_mem, GPU_MAX_DEVICES);
    (void)csv_parse_i64(alloc_t != NULL ? (const char *)alloc_t : "",
                        g->alloc_mem, GPU_MAX_DEVICES);
    (void)csv_parse_i64(max_t != NULL ? (const char *)max_t : "",
                        g->max_used, GPU_MAX_DEVICES);
    g->accounted = 0;
    g->kill_pending = 0;
    g->over_flag = sqlite3_column_int(stmt, 6) ? 1 : 0;
  }

  sqlite3_finalize(stmt);
  return 1;
}

#endif /* LT_GPU */
