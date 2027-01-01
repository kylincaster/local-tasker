#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "defaults.h"
#include "config.h"
#include "main.h"
#include "user.h"
#include "sqlite.h"
#include "utils.h"
#include "error.h"
#ifdef LT_GPU
#include "gpu.h"
#endif

sqlite3 *db = NULL;
char sql[1024*16] = "";

const char *get_sqlite_path() {
  const char *str = config_resolve_path(config_global()->sqlite_path);
  if (str == NULL || strlen(str) == 0) {
    return DEFAULT_SQLITE_PATH;
  }
  return str;
}

/* Copy a DB text column into a fresh allocation. NULL columns and the
 * historical "(null)"/"(..)" sentinels all mean "no value". The value is copied
 * with its own length: the old read_DB() callers strcpy()'d the column into the
 * shared 16 KB `sql` buffer first, which truncated long values and crashed on
 * a NULL column. Allocation failure leaves *dst NULL. */
static void copy_with_nullcheck(char **dst, const char *src) {
  size_t n;

  if (src == NULL || src[0] == '\0' || strcmp(src, "(null)") == 0 ||
      strcmp(src, "(NULL)") == 0 || strcmp(src, "(..)") == 0) {
    *dst = NULL;
    return;
  }
  n = strlen(src);
  *dst = (char *)malloc(n + 1);
  if (*dst == NULL)
    return;
  memcpy(*dst, src, n + 1);
}

static int callback(void *max, int argc, char **argv, char **azColName) {
  if (argv[0]) {
    *(int *)max = atoi(argv[0]);
  } else {
    *(int *)max = 0;
  }
  return 0;
}

static int check_order_id(const char *op, int* err) {
  char *err_msg = NULL;
  snprintf(sql, sizeof(sql), "SELECT %s(order_id) FROM Jobs", op);
  int value = 0;
  int rc = sqlite3_exec(db, sql, callback, &value, &err_msg);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[check_order_id] SQL error: %s, sql: %s\n", sql, err_msg);
    sqlite3_free(err_msg);
    err[0] = -1;
  } else {
    err[0] = 0;
  }
  return value;
}

static int max_order_id(int* err) { return check_order_id("MAX", err); }

static int min_order_id(int* err) { return check_order_id("MIN", err); }

static int get_order_id(int jobid, int* err) {
  sqlite3_stmt *stmt = NULL;
  snprintf(sql, sizeof(sql), "SELECT order_id FROM Jobs WHERE jobid=%d", jobid);
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, 0);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[get_order_id] SQL error: %s\n", sqlite3_errmsg(db));
    if (stmt) sqlite3_finalize(stmt);
    err[0] = -1;
    return 0;
  }
  rc = sqlite3_step(stmt);
  if (rc == SQLITE_ROW) {
    int value = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    err[0] = 0;
    return value;
  }
  /* No row found — new job not yet in DB */
  sqlite3_finalize(stmt);
  err[0] = -1;
  return 0;
}

int close_sqlite() {
  sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", 0, 0, 0);
  return sqlite3_close(db);
}

/* Work-tree tag column. Added last so the positional reads in read_DB() keep
 * their historical indices: base columns, schedule_time, res_*, work_tree. */
static int add_work_tree_column(const char *table) {
  char stmt[256];
  char *err_msg = NULL;
  int rc;

  snprintf(stmt, sizeof(stmt),
           "ALTER TABLE %s ADD COLUMN work_tree TEXT NOT NULL DEFAULT ''",
           table);
  rc = sqlite3_exec(db, stmt, 0, 0, &err_msg);
  if (rc != SQLITE_OK) {
    if (err_msg == NULL || strstr(err_msg, "duplicate column name") == NULL) {
      fprintf(stderr, "[open_sqlite] cannot add work_tree to %s: %s\n", table,
              err_msg ? err_msg : "unknown error");
      sqlite3_free(err_msg);
      return -1;
    }
  }
  sqlite3_free(err_msg);
  return 0;
}

/* Append the resource-monitoring columns. Older databases get them through
 * ALTER TABLE; the columns are deliberately NOT in CREATE TABLE so that a
 * fresh and an upgraded database have the same column order (create first,
 * then ALTER schedule_time, then these). A duplicate-column error on a table
 * that already has them is expected and ignored. */
static int add_resource_columns(const char *table) {
  static const char *cols[] = {
      "res_cpu_user_us INT NOT NULL DEFAULT 0",
      "res_cpu_sys_us INT NOT NULL DEFAULT 0",
      "res_cpu_total_us INT NOT NULL DEFAULT 0",
      "res_wall_us INT NOT NULL DEFAULT 0",
      "res_rss_cur_kb INT NOT NULL DEFAULT 0",
      "res_rss_sum_kb INT NOT NULL DEFAULT 0",
      "res_rss_peak_kb INT NOT NULL DEFAULT 0",
      "res_rss_samples INT NOT NULL DEFAULT 0",
      "res_cpu_valid INT NOT NULL DEFAULT 0",
      "res_rss_valid INT NOT NULL DEFAULT 0",
      "res_virt_kb INT NOT NULL DEFAULT 0",
      "res_virt_valid INT NOT NULL DEFAULT 0",
  };
  char stmt[256];
  char *err_msg = NULL;

  for (size_t i = 0; i < sizeof(cols) / sizeof(cols[0]); i++) {
    snprintf(stmt, sizeof(stmt), "ALTER TABLE %s ADD COLUMN %s", table,
             cols[i]);
    if (sqlite3_exec(db, stmt, 0, 0, &err_msg) != SQLITE_OK) {
      /* "duplicate column name" means this database is already migrated. */
      if (err_msg == NULL || strstr(err_msg, "duplicate column name") == NULL) {
        fprintf(stderr, "[open_sqlite] cannot add column to %s: %s\n",
                table, err_msg ? err_msg : "unknown error");
        sqlite3_free(err_msg);
        return -1;
      }
      sqlite3_free(err_msg);
      err_msg = NULL;
    }
  }
  return 0;
}

int open_sqlite() {
  const char *path = get_sqlite_path();
  int rc;
  int error_flag = 0;

  rc = sqlite3_open(path, &db);
  if (rc) {
    printf("Can't open database: %s\n", sqlite3_errmsg(db));
    sqlite3_close(db);
    return -1;
  }

  /* WAL: writes don't block reads. busy_timeout: retry on SQLITE_BUSY */
  sqlite3_exec(db, "PRAGMA journal_mode=WAL", 0, 0, 0);
  sqlite3_exec(db, "PRAGMA busy_timeout=5000", 0, 0, 0);

  char *zErrMsg = 0;
  char *sql =
      "CREATE TABLE IF NOT EXISTS Jobs("
      "jobid INT PRIMARY KEY     NOT NULL,"
      "command           TEXT    NOT NULL,"
      "state             INT     NOT NULL,"
      "output_filename   TEXT    NOT NULL,"
      "store_output      INT     NOT NULL,"
      "pid               INT     NOT NULL,"
      "uid               INT     NOT NULL,"
      "should_keep_finished INT NOT NULL,"
      "depend_on         INT     NOT NULL,"
      "depend_on_size    INT     NOT NULL,"
      "notify_errorlevel_to INT   NOT NULL,"
      "notify_errorlevel_to_size INT NOT NULL,"
      "dependency_errorlevel INT NOT NULL,"
      "label TEXT NOT NULL,"
      "email TEXT NOT NULL,"
      "num_slots INT NOT NULL, "
      "errorlevel INT NOT NULL, died_by_signal INT NOT NULL, signal INT NOT "
      "NULL, "
      "user_sec INT NOT NULL, system_sec INT NOT NULL, real_sec INT NOT "
      "NULL, skipped INT NOT NULL, "
      "ptr TEXT NOT NULL, nchars INT NOT NULL, allocchars INT NOT NULL, wall_time INT NOT NULL,"
      "enqueue_time INT NOT NULL, start_time INT NOT NULL, end_time INT NOT "
      "NULL, "
      "pause_time INT NOT NULL, pause_duration INT NOT NULL, end_time_ms "
      "INT NOT NULL, "
      "order_id INT NOT NULL, command_strip INT NOT NULL, work_dir TEXT    NOT "
      "NULL);";

  rc = sqlite3_exec(db, sql, 0, 0, &zErrMsg);
  if (rc == SQLITE_OK)
      sqlite3_exec(db, "ALTER TABLE Jobs ADD COLUMN schedule_time INT NOT NULL DEFAULT 0", 0, 0, 0);
  if (add_resource_columns("Jobs") != 0)
    error_flag--;
  if (add_work_tree_column("Jobs") != 0)
    error_flag--;

  if (rc != SQLITE_OK) {
    sqlite3_free(zErrMsg);
    error_flag--;
  } else {
    printf("Table Jobs created successfully\n");
  }

  char *sql2 =
      "CREATE TABLE IF NOT EXISTS Finished("
      "jobid INT PRIMARY KEY     NOT NULL,"
      "command           TEXT    NOT NULL,"
      "state             INT     NOT NULL,"
      "output_filename   TEXT    NOT NULL,"
      "store_output      INT     NOT NULL,"
      "pid               INT     NOT NULL,"
      "uid               INT     NOT NULL,"
      "should_keep_finished INT NOT NULL,"
      "depend_on         INT     NOT NULL,"
      "depend_on_size    INT     NOT NULL,"
      "notify_errorlevel_to INT   NOT NULL,"
      "notify_errorlevel_to_size INT NOT NULL,"
      "dependency_errorlevel INT NOT NULL,"
      "label TEXT NOT NULL,"
      "email TEXT NOT NULL,"
      "num_slots INT NOT NULL, "
      "errorlevel INT NOT NULL, died_by_signal INT NOT NULL, signal INT NOT "
      "NULL, "
      "user_sec INT NOT NULL, system_sec INT NOT NULL, real_sec INT NOT "
      "NULL, skipped INT NOT NULL, "
      "ptr TEXT NOT NULL, nchars INT NOT NULL, allocchars INT NOT NULL, wall_time INT NOT NULL,"
      "enqueue_time INT NOT NULL, start_time INT NOT NULL, end_time INT NOT "
      "NULL, "
      "pause_time INT NOT NULL, pause_duration INT NOT NULL, end_time_ms "
      "INT NOT NULL, "
      "order_id INT NOT NULL, command_strip INT NOT NULL, work_dir TEXT NOT "
      "NULL);";

  rc = sqlite3_exec(db, sql2, 0, 0, &zErrMsg);
  if (rc == SQLITE_OK)
      sqlite3_exec(db, "ALTER TABLE Finished ADD COLUMN schedule_time INT NOT NULL DEFAULT 0", 0, 0, 0);
  if (add_resource_columns("Finished") != 0)
    error_flag--;
  if (add_work_tree_column("Finished") != 0)
    error_flag--;

  if (rc != SQLITE_OK) {
    printf("[open_sqlite1] SQL error: %s\n", zErrMsg);
    sqlite3_free(zErrMsg);
    error_flag--;
  } else {
    printf("Table Finished created successfully\n");
  }

  sql =
      "CREATE TABLE IF NOT EXISTS Global("
      "id INT PRIMARY KEY NOT NULL,"
      "JOBIDs INT NOT NULL); INSERT OR IGNORE INTO Global (id, JOBIDs) VALUES (1, 1000);";
  rc = sqlite3_exec(db, sql, 0, 0, &zErrMsg);
  if (rc != SQLITE_OK) {
    printf("[open_sqlite2] SQL error: %s\n", zErrMsg);
    sqlite3_free(zErrMsg);
    error_flag--;
  }
#ifdef LT_GPU
  /* GPU job data lives in its own GpuJobs table, never in Jobs/Finished.
   * Create it before s_read_sqlite() calls read_DB()/gpu_db_load(). */
  if (gpu_db_init() != 0) {
    fprintf(stderr,
            "[open_sqlite] cannot initialise GPU job table (GPU jobs will not "
            "persist)\n");
  }
#endif
  return error_flag;
}


/**
 * 修改整型字段值
 */
int update_field_int64(const char *tableName, int jobid, const char *columnName, int64_t newValue) {
    sqlite3_stmt *stmt = NULL;
    char sql[512];
    int rc;
    
    snprintf(sql, sizeof(sql), 
             "UPDATE %s SET %s = ? WHERE jobid = ?;", 
             tableName, columnName);
    
    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "Failed to prepare statement: %s\n", sqlite3_errmsg(db));
        return -1;
    }
    
    sqlite3_bind_int64(stmt, 1, newValue);
    sqlite3_bind_int(stmt, 2, jobid);
    
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        fprintf(stderr, "Update failed: %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return -1;
    }
    
    sqlite3_finalize(stmt);
    return 0;
}

int get_jobids_DB() {
  char *err_msg = 0;
  char *local_sql = "SELECT JOBIDs FROM Global WHERE id=1;";
  int value = 0;
  int rc = sqlite3_exec(db, local_sql, callback, &value, &err_msg);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[get_jobids_DB] SQL error: %s\n", err_msg);
    sqlite3_free(err_msg);
    return -1;
  }
  return value;
}

/* Startup-only: validate seed value against existing Jobs/Finished tables,
 * bump if needed to prevent duplicates, then write Global.
 * If value <= 0, no valid seed — derive from existing data or default 1000. */
int init_jobids_DB(int value) {
  if (!db) {
    fprintf(stderr, "[init_jobids_DB] db is NULL\n");
    return -1;
  }

  int max_id = 0;
  char *err_msg = 0;

  snprintf(sql, sizeof(sql), "SELECT MAX(jobid) FROM Jobs;");
  int rc = sqlite3_exec(db, sql, callback, &max_id, &err_msg);
  if (rc != SQLITE_OK) { sqlite3_free(err_msg); err_msg = 0; }

  snprintf(sql, sizeof(sql), "SELECT MAX(jobid) FROM Finished;");
  rc = sqlite3_exec(db, sql, callback, &max_id, &err_msg);
  if (rc != SQLITE_OK) { sqlite3_free(err_msg); err_msg = 0; }

  if (value <= 0) {
    value = max_id > 0 ? max_id + 1 : 1000;
    printf("[init_jobids_DB] no valid seed — using %d\n", value);
  } else if (value <= max_id) {
    printf("[init_jobids_DB] bump %d → %d (existing max)\n",
            value, max_id + 1);
    value = max_id + 1;
  }

  snprintf(sql, sizeof(sql), "INSERT OR REPLACE INTO Global (id, JOBIDs) VALUES (1, %d);",
          value);
  rc = sqlite3_exec(db, sql, 0, 0, &err_msg);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[init_jobids_DB] SQL error (rc=%d): %s\n",
            rc, err_msg ? err_msg : "(no message)");
    sqlite3_free(err_msg);
    return -1;
  }
  return value;
}

/* Write value to Global without validation (normal operation). */
int set_jobids_DB(int value) {
  if (!db) {
    fprintf(stderr, "[set_jobids_DB] db is NULL\n");
    return -1;
  }
  char *err_msg = 0;
  snprintf(sql, sizeof(sql), "INSERT OR REPLACE INTO Global (id, JOBIDs) VALUES (1, %d);",
          value);
  int rc = sqlite3_exec(db, sql, 0, 0, &err_msg);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[set_jobids_DB] SQL error (rc=%d): %s\n",
            rc, err_msg ? err_msg : "(no message)");
    sqlite3_free(err_msg);
    return -1;
  }
  return 0;
}

// return error code
int delete_DB(int jobid, const char *table) {
  snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE jobid=%d;", table, jobid);
  char *errmsg = NULL;

  if (sqlite3_exec(db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
    fprintf(stderr, "[delete_DB] SQL error: %s by %s\n", errmsg, sql);
    sqlite3_free(errmsg);
    return -1; //返回-1表示删除失败
  }
  return 0; //返回0表示删除成功
}

static int edit_DB(struct Job *job, const char *table, const char *action) {
  struct Result *result = &(job->result);
  struct Procinfo *info = &(job->info);
  struct ResourceStats *resource = &(job->resource);
  const char *label = job->label == NULL ? "(..)" : job->label;
  int err = 0;
  int order_id = get_order_id(job->jobid, &err);
  if (err != 0) {
    order_id = max_order_id(&err) + 1;
    if (err !=0) return -1;
  }
  char *depend_on = ints_to_chars(job->depend_on_size, job->depend_on, ",");
  char *notify_errorlevel_to = ints_to_chars(job->notify_errorlevel_to_size,
                                             job->notify_errorlevel_to, ",");

  /* NULL text columns are written as empty strings. Passing NULL to
   * sqlite3_mprintf("%q") produced the literal "(NULL)" in the database (the
   * old code relied on glibc's sprintf printing "(null)" for %s, which sqlite
   * does not), so a job without a label/ptr round-tripped as that text. Empty
   * strings are mapped back to NULL by copy_with_nullcheck(). */
  char *esc_command =
      sqlite3_mprintf("%q", job->command != NULL ? job->command : "");
  char *esc_output =
      sqlite3_mprintf("%q", job->output_filename != NULL ? job->output_filename : "");
  char *esc_depend = sqlite3_mprintf("%q", depend_on != NULL ? depend_on : "");
  char *esc_notify =
      sqlite3_mprintf("%q", notify_errorlevel_to != NULL ? notify_errorlevel_to : "");
  char *esc_label = sqlite3_mprintf("%q", label);
  char *esc_ptr = sqlite3_mprintf("%q", info->ptr != NULL ? info->ptr : "");
  char *esc_work_dir =
      sqlite3_mprintf("%q", job->work_dir != NULL ? job->work_dir : "");
  char *esc_work_tree =
      sqlite3_mprintf("%q", job->work_tree != NULL ? job->work_tree : "");

  /* sqlite3_mprintf() returns NULL on allocation failure. Feeding that NULL to
   * the statement builder would end up as an empty field instead of the real
   * value, so give up on this row instead. */
  if (esc_command == NULL || esc_output == NULL || esc_depend == NULL ||
      esc_notify == NULL || esc_label == NULL || esc_ptr == NULL ||
      esc_work_dir == NULL || esc_work_tree == NULL) {
    warning("Cannot escape job %i for table %s: out of memory", job->jobid,
            table);
    free(depend_on);
    free(notify_errorlevel_to);
    sqlite3_free(esc_command);
    sqlite3_free(esc_output);
    sqlite3_free(esc_depend);
    sqlite3_free(esc_notify);
    sqlite3_free(esc_label);
    sqlite3_free(esc_ptr);
    sqlite3_free(esc_work_dir);
    sqlite3_free(esc_work_tree);
    return -1;
  }

  int uid = job->user ? (int)job->user->uid : -1;

  /* Bounded write into the shared 16 KB `sql` buffer. It used to be sprintf():
   * a long command/label/work-tree (or a large escaped ptr) could run past the
   * buffer and corrupt whatever follows it. If the statement does not fit, the
   * job is not persisted and a warning says so -- never a truncated statement
   * handed to sqlite3_exec(), and never an overflow. */
  int qlen = snprintf(
      sql, sizeof(sql),
      "%s INTO %s (jobid, command, state, output_filename, store_output, pid, "
      "uid, should_keep_finished, depend_on, depend_on_size,"
      "notify_errorlevel_to, notify_errorlevel_to_size, "
      "dependency_errorlevel,label,email,num_slots,errorlevel,died_by_signal," /* email column kept for backward compat */
      "signal,user_sec,system_sec,real_sec,skipped,"
      "ptr,nchars,allocchars,wall_time,schedule_time,"
      "enqueue_time,start_time,end_time,"
      "pause_time,pause_duration,end_time_ms, "
      "order_id, command_strip, work_dir,"
      "res_cpu_user_us,res_cpu_sys_us,res_cpu_total_us,res_wall_us,"
      "res_rss_cur_kb,res_rss_sum_kb,res_rss_peak_kb,res_rss_samples,"
      "res_cpu_valid,res_rss_valid,res_virt_kb,res_virt_valid,work_tree)"
      "VALUES (%d,'%s',%d,'%s',%d,%d,%d,%d,'%s',%d,'%s',%d,%d,'%s','',%d,"
      "%d,%d,%d,%ld,%ld,%ld,%d,"
      "'%s',%d,%d,%ld,%ld,'%ld','%ld','%ld','%ld','%ld','%ld', "
      "%d, %d,'%s',"
      "%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%d,%d,%lld,%d,'%s');",
      action, table, job->jobid, esc_command, job->state, esc_output,
      job->store_output, job->pid, uid, job->should_keep_finished,
      esc_depend, // job->depend_on,
      job->depend_on_size, esc_notify, job->notify_errorlevel_to_size,
      job->dependency_errorlevel, esc_label, job->num_slots,
      result->errorlevel, result->died_by_signal, result->signal,
      result->user_sec, result->system_sec, result->real_sec, result->skipped,
      esc_ptr, info->nchars, info->allocchars, job->wall_time, job->schedule_time, info->enqueue_time,
      info->start_time, info->end_time,
      info->pause_time, info->pause_duration, info->boot_time,
      order_id, job->command_strip, esc_work_dir,
      (long long)resource->cpu_user_us,
      (long long)resource->cpu_sys_us,
      (long long)resource->cpu_total_us,
      (long long)resource->wall_us,
      (long long)resource->rss_cur_kb,
      (long long)resource->rss_sum_kb,
      (long long)resource->rss_peak_kb,
      (long long)resource->rss_samples,
      resource->cpu_valid,
      resource->rss_valid,
      (long long)resource->virt_kb,
      resource->virt_valid,
      esc_work_tree);

  free(depend_on);
  free(notify_errorlevel_to);

  sqlite3_free(esc_command);
  sqlite3_free(esc_output);
  sqlite3_free(esc_depend);
  sqlite3_free(esc_notify);
  sqlite3_free(esc_label);
  sqlite3_free(esc_ptr);
  sqlite3_free(esc_work_dir);
  sqlite3_free(esc_work_tree);

  if (qlen < 0 || (size_t)qlen >= sizeof(sql)) {
    warning("SQL statement for job %i in %s is too long (%i bytes, max %u); "
            "not persisted",
            job->jobid, table, qlen, (unsigned)sizeof(sql));
    return -1;
  }

  char *errmsg = NULL;
  int rs = sqlite3_exec(db, sql, NULL, NULL, &errmsg);

  if (rs != SQLITE_OK) {
    fprintf(stderr, "[insert_DB] SQL error: %s by %s\n", errmsg, sql);
    sqlite3_free(errmsg);
    return -1; // 返回-1表示插入失败
  }
  return 0; // 返回0表示插入成功
}

int insert_DB(struct Job *job, const char *table) {
  return edit_DB(job, table, "INSERT");
}

int insert_or_replace_DB(struct Job *job, const char *table) {
  return edit_DB(job, table, "INSERT OR REPLACE");
}

//return error code
static int set_order_id_DB(int jobid, int order_id) {
  char *err_msg = 0;
  snprintf(sql, sizeof(sql), "UPDATE Jobs SET order_id=%d WHERE jobid=%d", order_id, jobid);
  int rc = sqlite3_exec(db, sql, 0, 0, &err_msg);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[movetop_DB] SQL error: %s\n", err_msg);
    sqlite3_free(err_msg);
    return -1;
  }
  return 0;
}

//return error code
int set_state_DB(int jobid, int state) {
  char *err_msg = 0;
  snprintf(sql, sizeof(sql), "UPDATE Jobs SET state=%d WHERE jobid=%d", state, jobid);
  int rc = sqlite3_exec(db, sql, 0, 0, &err_msg);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[movetop_DB] SQL error: %s\n", err_msg);
    sqlite3_free(err_msg);
    return -1;
  }
  return 0;
}

/* Persist one job's work-tree tag. An empty/NULL value clears it. */
int set_work_tree_DB(int jobid, const char *table, const char *work_tree) {
  sqlite3_stmt *stmt = NULL;
  char stmt_sql[256];
  int rc;

  if (work_tree == NULL)
    work_tree = "";
  snprintf(stmt_sql, sizeof(stmt_sql),
           "UPDATE %s SET work_tree = ? WHERE jobid = ?;", table);
  rc = sqlite3_prepare_v2(db, stmt_sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "Failed to prepare statement: %s\n", sqlite3_errmsg(db));
    return -1;
  }
  sqlite3_bind_text(stmt, 1, work_tree, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt, 2, jobid);
  rc = sqlite3_step(stmt);
  if (rc != SQLITE_DONE) {
    fprintf(stderr, "Update work_tree failed: %s\n", sqlite3_errmsg(db));
    sqlite3_finalize(stmt);
    return -1;
  }
  /* The caller resolved the job from memory, so exactly one row must exist.
   * Treat a missing row as a persistence failure instead of silently clearing
   * only the in-memory tag. */
  if (sqlite3_changes(db) != 1) {
    fprintf(stderr, "Update work_tree: no row for job %d in %s\n", jobid,
            table);
    sqlite3_finalize(stmt);
    return -1;
  }
  sqlite3_finalize(stmt);
  return 0;
}

int swap_DB(int jobid0, int jobid1) {
  int err0, err1, err = 0;
  int id0 = get_order_id(jobid0, &err0);
  int id1 = get_order_id(jobid1, &err1);
  if (err0 == 0 && err1 == 0) {
    err0 = set_order_id_DB(jobid0, id1);
    err1 = set_order_id_DB(jobid1, id0);
    if (err0 != 0 || err1 != 0) {
      err = -1;
    }
  } else {
    err = -1;
  }
  return err;
}

int movetop_DB(int jobid) {
  int err;
  int order_id = min_order_id(&err) - 1;
  if (err != 0) {
    return err;
  }
  return set_order_id_DB(jobid, order_id);
}

int movebottom_DB(int jobid) {
  int err;
  int order_id = max_order_id(&err) + 1;
  if (err != 0) {
    return err;
  }
  return set_order_id_DB(jobid, order_id);
}

/*
static void clear_DB(const char* table) {
    char* err_msg;
    snprintf(sql, sizeof(sql), "DELETE FROM %s", table);
    int rc = sqlite3_exec(db, sql, 0, 0, &err_msg);
    if (rc != SQLITE_OK ) {
        fprintf(stderr, "[clear_DB] SQL error: %s\n", err_msg);
        sqlite3_free(err_msg);
    }
}
*/

// return error code
int read_jobid_DB(int **jobids, const char *table) {
  int n = 0;
  snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s;", table);

  sqlite3_stmt *stmt;
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[read_jobid_DB] SQL error: %s by %s\n",
            sqlite3_errmsg(db), sql);
    return -1;
  }

  if (sqlite3_step(stmt) == SQLITE_ROW) {
    n = sqlite3_column_int(stmt, 0);
  }
  sqlite3_finalize(stmt);

  if (n <= 0)
    return 0;
  *jobids = (int *)malloc((size_t)n * sizeof(int));

  snprintf(sql, sizeof(sql), "SELECT jobid FROM %s ORDER BY order_id;", table);
  rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[read_jobid_DB] SQL error: %s from %s\n",
            sqlite3_errmsg(db), sql);
    free(*jobids);
    return -1;
  }

  int i = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    (*jobids)[i++] = sqlite3_column_int(stmt, 0);
  }
  sqlite3_finalize(stmt);

  return n;
}

struct Job *read_DB(int jobid, const char *table) {
  struct Job *job = (struct Job *)calloc(1, sizeof(struct Job));
  if (job == NULL) return NULL;
  struct Result *result = &(job->result);
  struct Procinfo *info = &(job->info);

  snprintf(sql, sizeof(sql), "SELECT * FROM %s WHERE jobid=%d;", table, jobid);

  sqlite3_stmt *stmt;
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "[read_DB] SQL error: %s\n", sqlite3_errmsg(db));
    free(job);
    return NULL;
  }

  rc = sqlite3_step(stmt);
  if (rc == SQLITE_ROW) {
    // 从查询结果中读取数据
    job->jobid = sqlite3_column_int(stmt, 0);

    copy_with_nullcheck(&(job->command),
                        (const char *)sqlite3_column_text(stmt, 1));

    job->state = sqlite3_column_int(stmt, 2);

    copy_with_nullcheck(&(job->output_filename),
                        (const char *)sqlite3_column_text(stmt, 3));

    job->store_output = sqlite3_column_int(stmt, 4);
    job->pid = sqlite3_column_int(stmt, 5);

    if (strcmp(table, "Jobs") == 0) {
        job->user = get_user_by_pid(job->pid);
    }
    if (job->user == NULL) {
        int saved_uid = sqlite3_column_int(stmt, 6);
        job->user = find_user_by_uid((uid_t)saved_uid);
    }
    job->should_keep_finished = sqlite3_column_int(stmt, 7);

    /* The list columns are stored as "1,2,3". chars_to_ints() tokenises in
     * place, so it needs its own copy of the text instead of the shared `sql`
     * buffer, and a NULL/empty column simply means "no list". */
    {
      const char *txt = (const char *)sqlite3_column_text(stmt, 8);
      int stored_size = sqlite3_column_int(stmt, 9);
      job->depend_on_size = 0;
      job->depend_on = NULL;
      if (txt != NULL && stored_size > 0) {
        char *list = strdup(txt);
        if (list != NULL) {
          job->depend_on = chars_to_ints(&job->depend_on_size, list, ",");
          free(list);
          if (job->depend_on == NULL)
            job->depend_on_size = 0;
        }
      }
    }

    {
      const char *txt = (const char *)sqlite3_column_text(stmt, 10);
      int stored_size = sqlite3_column_int(stmt, 11);
      job->notify_errorlevel_to_size = 0;
      job->notify_errorlevel_to = NULL;
      if (txt != NULL && stored_size > 0) {
        char *list = strdup(txt);
        if (list != NULL) {
          job->notify_errorlevel_to =
              chars_to_ints(&job->notify_errorlevel_to_size, list, ",");
          free(list);
          if (job->notify_errorlevel_to == NULL)
            job->notify_errorlevel_to_size = 0;
        }
      }
    }

    job->dependency_errorlevel = sqlite3_column_int(stmt, 12);

    copy_with_nullcheck(&(job->label),
                        (const char *)sqlite3_column_text(stmt, 13));

    /* column 14 (email) — removed, use --on-finish instead */

    job->num_slots = sqlite3_column_int(stmt, 15);

    result->errorlevel = sqlite3_column_int(stmt, 16);
    result->died_by_signal = sqlite3_column_int(stmt, 17);
    result->signal = sqlite3_column_int(stmt, 18);
    result->user_sec = sqlite3_column_int(stmt, 19);
    result->system_sec = sqlite3_column_int(stmt, 20);
    result->real_sec = sqlite3_column_int(stmt, 21);
    result->skipped = sqlite3_column_int(stmt, 22);

    copy_with_nullcheck(&(info->ptr),
                        (const char *)sqlite3_column_text(stmt, 23));
    /* nchars/allocchars must describe the buffer that was actually allocated.
     * Trusting the stored allocchars let a restored job look bigger than it is,
     * so the next pinfo_addinfo() skipped its realloc and wrote past the end of
     * the heap block (that path is reached when a restored job finishes). */
    if (info->ptr != NULL) {
      info->nchars = (int)strlen(info->ptr);
      info->allocchars = info->nchars + 1;
    } else {
      info->nchars = 0;
      info->allocchars = 0;
    }

    job->wall_time = sqlite3_column_int64(stmt, 26);
    info->enqueue_time = sqlite3_column_int64(stmt, 27);
    info->start_time = sqlite3_column_int64(stmt, 28);
    info->end_time = sqlite3_column_int64(stmt, 29);

    info->pause_time = sqlite3_column_int64(stmt, 30);
    info->pause_duration = sqlite3_column_int64(stmt, 31);
    info->boot_time = sqlite3_column_int64(stmt, 32);
    job->command_strip = sqlite3_column_int(stmt, 34);

    copy_with_nullcheck(&(job->work_dir),
                        (const char *)sqlite3_column_text(stmt, 35));

    job->schedule_time = sqlite3_column_int64(stmt, 36);

    job->resource.cpu_user_us = sqlite3_column_int64(stmt, 37);
    job->resource.cpu_sys_us = sqlite3_column_int64(stmt, 38);
    job->resource.cpu_total_us = sqlite3_column_int64(stmt, 39);
    job->resource.wall_us = sqlite3_column_int64(stmt, 40);
    job->resource.rss_cur_kb = sqlite3_column_int64(stmt, 41);
    job->resource.rss_sum_kb = sqlite3_column_int64(stmt, 42);
    job->resource.rss_peak_kb = sqlite3_column_int64(stmt, 43);
    job->resource.rss_samples = sqlite3_column_int64(stmt, 44);
    job->resource.cpu_valid = sqlite3_column_int(stmt, 45);
    job->resource.rss_valid = sqlite3_column_int(stmt, 46);
    job->resource.virt_kb = sqlite3_column_int64(stmt, 47);
    job->resource.virt_valid = sqlite3_column_int(stmt, 48);
    job->resource.rss_last_sample = 0;

    /* Last column added by add_work_tree_column(); older databases get it via
     * ALTER TABLE, so a row always has it by the time read_DB() runs. */
    {
      const char *wt = (const char *)sqlite3_column_text(stmt, 49);
      if (wt != NULL && wt[0] != '\0') {
        job->work_tree = strdup(wt);
      } else {
        job->work_tree = NULL;
      }
    }

  } else {
    fprintf(stderr, "[read_DB] no row found for job %d in %s\n", jobid, table);
    sqlite3_finalize(stmt);
    free(job);
    return NULL;
  }

  sqlite3_finalize(stmt);
#ifdef LT_GPU
  /* Attach the job's GPU request/assignment/usage from the separate GpuJobs
   * table. For CPU jobs there is no row and job->gpu stays NULL. */
  if (gpu_db_load(job) < 0)
    warning("read_DB: cannot load GPU data for job %i", job->jobid);
#endif
  return job;
}
