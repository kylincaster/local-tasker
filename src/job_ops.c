/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Server-side job display and listing operations.
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cjson/cJSON.h"
#include "main.h"
#include "user.h"
#include "vec.h"
#include "job_ops.h"
#include "jobs.h"
#include "list.h"
#include "info.h"
#include "resource.h"
#include "print.h"
#include "runtime_limit.h"
#include "error.h"
#include "server_user.h"
#include "cgroups.h"
#include "gpu.h"
#ifdef LT_CPU_BIND
#include "cpu_bind.h"
#endif
#include "utils.h"

static void send_state(int s, struct Job *p) {
  struct Msg m = default_msg();
  m.type = ANSWER_STATE;
  /* Keep the bare enum in place for protocol compatibility and add whether
   * the finished job actually failed, so `-s` can print "failed" instead of
   * "finished" without a second round-trip. */
  m.u.state_info.state = p->state;
  m.u.state_info.failed = job_result_failed(p);
  send_msg(s, &m);
}

#ifdef LT_GPU
static cJSON *gpu_mb_array(const int64_t *vals, int count) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == NULL)
    return NULL;
  for (int i = 0; i < count; i++) {
    cJSON *num = cJSON_CreateNumber((double)vals[i] / (1024.0 * 1024.0));
    if (num == NULL) {
      cJSON_Delete(arr);
      return NULL;
    }
    cJSON_AddItemToArray(arr, num);
  }
  return arr;
}

static int add_gpu_json_fields(struct Job *p, cJSON *job) {
  const struct GpuJob *g = p->gpu;
  if (g == NULL || !g->is_gpu)
    return 1;
  int assigned = g->assigned_count > 0;
  int nids = assigned ? g->assigned_count : g->req_count;
  if (nids > GPU_MAX_DEVICES)
    nids = GPU_MAX_DEVICES;
  const int *ids = assigned ? g->gpu_id : g->req_id;
  cJSON *ids_arr = cJSON_CreateIntArray(ids, nids);
  if (ids_arr == NULL)
    return 0;
  cJSON_AddItemToObject(job, "gpu_ids", ids_arr);

  cJSON *req = gpu_mb_array(assigned ? g->assigned_req_mem : g->req_mem,
                            nids);
  if (req == NULL)
    return 0;
  cJSON_AddItemToObject(job, "gpu_req_mb", req);

  int64_t zeros[GPU_MAX_DEVICES];
  memset(zeros, 0, sizeof(zeros));
  cJSON *alloc = gpu_mb_array(assigned ? g->alloc_mem : zeros, nids);
  if (alloc == NULL)
    return 0;
  cJSON_AddItemToObject(job, "gpu_alloc_mb", alloc);
  cJSON *mx = gpu_mb_array(assigned ? g->max_used : zeros, nids);
  if (mx == NULL)
    return 0;
  cJSON_AddItemToObject(job, "gpu_max_mb", mx);

  cJSON *over = cJSON_CreateBool(g->over_flag ? 1 : 0);
  if (over == NULL)
    return 0;
  cJSON_AddItemToObject(job, "gpu_over", over);
  return 1;
}
#endif

static int add_job_to_json_array(struct Job *p, cJSON *jobs) {
  cJSON *job = cJSON_CreateObject();
  if (job == NULL) { error("Error initializing JSON object for job %i.", p->jobid); return 0; }
  cJSON_AddItemToArray(jobs, job);

  cJSON *field;

#define ADD_NUM(key, val) \
  do { field = cJSON_CreateNumber(val); \
       if (field == NULL) return 0; \
       cJSON_AddItemToObject(job, key, field); } while(0)

#define ADD_STR(key, val) \
  do { field = cJSON_CreateStringReference(val); \
       if (field == NULL) return 0; \
       cJSON_AddItemToObject(job, key, field); } while(0)

  ADD_NUM("jobid",     p->jobid);
  /* Only the presence of a tag is exposed, never its value. */
  {
    field = cJSON_CreateBool(work_tree_job_has_tag(p));
    if (field != NULL)
      cJSON_AddItemToObject(job, "tagged", field);
  }
  {
    /* The state names in jstate2string() are padded for the -l columns.
     * JSON consumers want "running", not "running ". A copied string is
     * required here: ADD_STR() creates a reference, and the buffer below is
     * on the stack. */
    const char *user_state = jstate2string_user(p);
    char state_buf[16];
    size_t stlen = strlen(user_state);
    while (stlen > 0 && user_state[stlen - 1] == ' ')
      stlen--;
    if (stlen >= sizeof(state_buf))
      stlen = sizeof(state_buf) - 1;
    memcpy(state_buf, user_state, stlen);
    state_buf[stlen] = '\0';
    field = cJSON_CreateString(state_buf);
    if (field == NULL) return 0;
    cJSON_AddItemToObject(job, "state", field);
  }
  ADD_STR("command",   job_command_shown(p));
  ADD_NUM("slots",     p->num_slots);
  if (p->user) {
    ADD_STR("user",    p->user->name);
    ADD_NUM("uid",     p->user->uid);
  } else {
    cJSON_AddItemToObject(job, "user", cJSON_CreateNull());
    cJSON_AddItemToObject(job, "uid", cJSON_CreateNull());
  }

  if (p->label)
    ADD_STR("label",   p->label);
  else
    cJSON_AddItemToObject(job, "label", cJSON_CreateNull());

  if (p->pid)
    ADD_NUM("pid",      p->pid);

  ADD_STR("output",    p->output_filename);

  if (p->work_dir)
    ADD_STR("workdir",  p->work_dir);

  /* dependencies */
  if (p->depend_on && p->depend_on_size > 0) {
    cJSON *deps = cJSON_CreateIntArray(p->depend_on, p->depend_on_size);
    if (deps) cJSON_AddItemToObject(job, "depend_on", deps);
  }

  /* wall-time limit */
  ADD_NUM("wall_time", i64abs(p->wall_time));

  /* CPU binding */
#ifdef LT_CPU_BIND
  if (p->cpu_alloc) {
    struct CpuAlloc *ca = (struct CpuAlloc *)p->cpu_alloc;
    char *cpus = cpu_bind_format_cpus(ca);
    char *mems = cpu_bind_format_mems(ca);
    if (cpus) { ADD_STR("cpu_set", cpus); free(cpus); }
    if (mems) { ADD_STR("numa_mems", mems); free(mems); }
  }
#endif

  /* GPU request/assignment/usage (only for GPU jobs) */
#ifdef LT_GPU
  if (!add_gpu_json_fields(p, job))
    return 0;
#endif

  /* time fields */
  time_t g_boot = p->info.boot_time;
  if (g_boot == 0)
    g_boot = time(NULL) - get_monotonic_sec();

  ADD_NUM("enqueue_ts", (double)(p->info.enqueue_time + g_boot));
  ADD_NUM("start_ts",   (double)(p->info.start_time + g_boot));
  if (p->info.pause_time != 0)
    ADD_NUM("pause_ts", (double)(p->info.pause_time + g_boot));
  if (p->state == FINISHED)
    ADD_NUM("end_ts",   (double)(p->info.end_time + g_boot));

  /* schedule */
  if (p->schedule_time > 0) {
    time_t boot = time(NULL) - get_monotonic_sec();
    ADD_NUM("schedule_ts", (double)(p->schedule_time + boot));
    time_t left = p->schedule_time - get_monotonic_sec();
    ADD_NUM("schedule_left", left > 0 ? (double)left : 0.0);
  }

  /* work time / elapsed */
  time_t t_work = get_work_time_by_job(p);
  if (t_work > 0) ADD_NUM("work_time", t_work);
  if (p->state == FINISHED && p->result.real_sec > 0)
    ADD_NUM("elapsed_time", p->result.real_sec);
  else if (p->state == RUNNING && p->info.start_time > 0)
    ADD_NUM("elapsed_time", get_monotonic_sec() - p->info.start_time);

  /* pause duration */
  time_t t_pause = p->info.pause_duration;
  if (p->info.pause_time != 0)
    t_pause += get_monotonic_sec() - p->info.pause_time;
  if (t_pause > 0) ADD_NUM("pause_time", t_pause);

  /* finished job info */
  if (p->state == FINISHED) {
    ADD_NUM("exitcode",  p->result.errorlevel);
    ADD_NUM("signal",    p->result.signal);
    ADD_NUM("realtime",  p->result.real_sec);
    ADD_NUM("cputime_us",  p->result.user_sec);
    ADD_NUM("cputime_sys", p->result.system_sec);
  }

  /* Whole-job resource usage (cgroup CPU + sampled RSS). Only emitted when it
   * was actually measured, so jobs from older databases keep their old JSON. */
  if (p->resource.cpu_valid) {
    ADD_NUM("cpu_user_us", (double)p->resource.cpu_user_us);
    ADD_NUM("cpu_sys_us",  (double)p->resource.cpu_sys_us);
    ADD_NUM("cpu_total_us", (double)p->resource.cpu_total_us);
    ADD_NUM("wall_us",     (double)p->resource.wall_us);
    ADD_NUM("cpu_efficiency", resource_cpu_efficiency(&p->resource));
  }
  if (p->resource.rss_valid) {
    ADD_NUM("rss_avg_kb",  (double)resource_rss_avg_kb(&p->resource));
    ADD_NUM("rss_peak_kb", (double)p->resource.rss_peak_kb);
    ADD_NUM("rss_cur_kb",  (double)p->resource.rss_cur_kb);
  }

  /* SLEEP check */
  if (p->state != FINISHED && p->state != PAUSE && is_sleep(p))
    ADD_NUM("in_sleep", 1);

#undef ADD_NUM
#undef ADD_STR

  return 1;
}

void s_list(int s, struct User *user, enum ListFormat listFormat, int jobid,
            const struct WorkTreeAuth *auth, int gpu_detail) {
#ifndef LT_GPU
  (void)gpu_detail;
#endif
  s_update_slots_usage();

  size_t an = vec_size(&active_jobs);
  size_t fn = vec_size(&finished_jobs);
  /* NULL, not uninitialised: the JSON branch below can `goto end` before
   * buffer is assigned (allocation failure), and end: frees it. */
  char *buffer = NULL;
  /* Visibility filter only: seeing a job in another tree (or hiding the
   * current one) never grants permission to operate on it. No --work-tree
   * means no filter: the list shows everything by default. */
  const char *filter = work_tree_list_filter(auth);

  if (listFormat == DEFAULT) {
    buffer = joblist_headers();
    send_list_line(s, buffer);
    free(buffer);

#ifdef LT_GPU
    if (gpu_detail) {
      char *detail = gpu_format_detail();
      if (detail != NULL) {
        send_list_line(s, detail);
        free(detail);
      }
    }
#endif

    for (size_t i = 0; i < an; i++) {
      struct Job *p = (struct Job *)vec_get(&active_jobs, i);
      if (p->state != HOLDING_CLIENT) {
        if ((!user || p->user == user || user == USER(0))
            && work_tree_list_visible(p, filter)) {
          buffer = joblist_line(p);
          send_list_line(s, buffer);
          free(buffer);
        }
      }
    }

    if (fn > 0 && an > 0)
      send_list_line(s, "----- Finished -----\n");

    for (size_t i = 0; i < fn; i++) {
      struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
      if ((!user || p->user == user || user == USER(0))
          && work_tree_list_visible(p, filter)) {
        buffer = joblist_line(p);
        send_list_line(s, buffer);
        free(buffer);
      }
    }
    if (!user || user == USER(0))
      s_user_status_all(s);
    else
      s_user_status(s, user);
  } else if (listFormat == JSON) {
    cJSON *jobs = cJSON_CreateArray();
    if (jobs == NULL) { error("Error initializing JSON array."); goto end; }

    if (jobid > 0) {
      /* single job lookup */
      struct Job *p = findjob(jobid);
      if (p && p->state != HOLDING_CLIENT && work_tree_list_visible(p, filter)) {
        if (add_job_to_json_array(p, jobs) == 0) goto end;
      }
      if (!p) {
        p = find_finished_job(jobid);
        if (p && work_tree_list_visible(p, filter)) {
          if (add_job_to_json_array(p, jobs) == 0) goto end;
        }
      }
    } else {
      for (size_t i = 0; i < an; i++) {
        struct Job *p = (struct Job *)vec_get(&active_jobs, i);
        if (p->state != HOLDING_CLIENT && work_tree_list_visible(p, filter)) {
          if (add_job_to_json_array(p, jobs) == 0) goto end;
        }
      }
      for (size_t i = 0; i < fn; i++) {
        struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
        if (work_tree_list_visible(p, filter)) {
          if (add_job_to_json_array(p, jobs) == 0) goto end;
        }
      }
    }

    buffer = cJSON_PrintUnformatted(jobs);
    if (buffer == NULL) { error("Error converting jobs to JSON."); goto end; }

    size_t buffer_strlen = strlen(buffer);
    char *newbuf = realloc(buffer, buffer_strlen + 2);
    if (newbuf == NULL) { free(buffer); buffer = NULL; goto end; }
    buffer = newbuf;
    strcat(buffer, "\n");
    send_list_line(s, buffer);

  end:
    cJSON_Delete(jobs);
    free(buffer);
  } else if (listFormat == TAB) {
    if (jobid > 0) {
      /* Single job lookup, mirroring the JSON branch above: active first,
       * then finished. A job that does not exist produces no line at all,
       * so the tab output stays machine-parseable (JSON prints "[]"). */
      struct Job *p = findjob(jobid);
      if (p == NULL)
        p = find_finished_job(jobid);
      if (p != NULL && p->state != HOLDING_CLIENT
          && work_tree_list_visible(p, filter)) {
        buffer = joblist_line_plain(p);
        send_list_line(s, buffer);
        free(buffer);
      }
      return;
    }
    for (size_t i = 0; i < an; i++) {
      struct Job *p = (struct Job *)vec_get(&active_jobs, i);
      if (p->state != HOLDING_CLIENT && work_tree_list_visible(p, filter)) {
        buffer = joblist_line_plain(p);
        send_list_line(s, buffer);
        free(buffer);
      }
    }
    for (size_t i = 0; i < fn; i++) {
      struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
      if (work_tree_list_visible(p, filter)) {
        buffer = joblist_line_plain(p);
        send_list_line(s, buffer);
        free(buffer);
      }
    }
  }
}

void s_list_all(int s, enum ListFormat listFormat,
                const struct WorkTreeAuth *auth) {
  char *buffer;
  const char *filter = work_tree_list_filter(auth);
  (void)listFormat;
  buffer = joblist_headers();
  send_list_line(s, buffer);
  free(buffer);

  size_t an = vec_size(&active_jobs);
  size_t fn = vec_size(&finished_jobs);

  for (size_t i = 0; i < an; i++) {
    struct Job *p = (struct Job *)vec_get(&active_jobs, i);
    if (p->state != HOLDING_CLIENT && work_tree_list_visible(p, filter)) {
      buffer = joblist_line(p);
      send_list_line(s, buffer);
      free(buffer);
    }
  }

  if (fn > 0 && an > 0)
    send_list_line(s, "\n ----- Finished -----\n");

  for (size_t i = 0; i < fn; i++) {
    struct Job *p = (struct Job *)vec_get(&finished_jobs, i);
    if (!work_tree_list_visible(p, filter))
      continue;
    buffer = joblist_line(p);
    send_list_line(s, buffer);
    free(buffer);
  }
}

void s_job_info(int s, int jobid) {
  struct Job *p = 0;
  struct Msg m = default_msg();

  if (jobid == -1) {
    if (busy_slots > 0) {
      if (vec_size(&active_jobs) == 0)
        error("Internal state WAITING, but no active job.");
      p = (struct Job *)vec_get(&active_jobs, 0);
    } else {
      size_t fn = vec_size(&finished_jobs);
      if (fn == 0) {
        send_list_line(s, "No jobs.\n");
        return;
      }
      p = (struct Job *)vec_get(&finished_jobs, fn - 1);
    }
  } else {
    p = get_job(jobid);
  }

  if (p == 0) {
    snprintf(buff, 255, "[s_job_info] Job %i not finished or not running.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  m.type = INFO_DATA;
  send_msg(s, &m);
  pinfo_dump(&p->info, s);
  fd_nprintf(s, 100, "Command: ");
  if (p->depend_on) {
    fd_nprintf(s, 100, "[%i,", p->depend_on[0]);
    for (int i = 1; i < p->depend_on_size; i++)
      fd_nprintf(s, 100, ",%i", p->depend_on[i]);
    fd_nprintf(s, 100, "]&& ");
  }
  const char *status = "";
  if (p->state != FINISHED) {
    if (p->state != PAUSE && is_sleep(p) == 1)
      status = " in SLEEP!";
  }
  {
    const char *cmd_shown = job_command_shown(p);
    write(s, cmd_shown, strlen(cmd_shown));
  }
  fd_nprintf(s, 100, "\n");
  fd_nprintf(s, 100, "User: %s [%d]\n", p->user->name, p->user->uid);
  /* Presence only: the tag value itself is a permission token and is never
   * printed. Keeps the detailed view consistent with the '#' list marker. */
  fd_nprintf(s, 100, "Work tree: %s\n",
             work_tree_job_has_tag(p) ? "Tagged" : "Untagged");
  fd_nprintf(s, 100, "State: %9s PID: %-6d%s\n", jstate2string_user(p), p->pid, status);
#ifdef LT_CPU_BIND
  if (p->cpu_alloc) {
      struct CpuAlloc *ca = (struct CpuAlloc *)p->cpu_alloc;
      char *cpus = cpu_bind_format_cpus(ca);
      char *mems = cpu_bind_format_mems(ca);
      fd_nprintf(s, 200, "Slots: %-3d  CPU: %s  NUMA: %s\n",
                 p->num_slots,
                 cpus ? cpus : "(none)",
                 mems ? mems : "(none)");
      free(cpus);
      free(mems);
  } else {
      fd_nprintf(s, 100, "Slots: %-3d  CPU: free\n", p->num_slots);
  }
#else
  fd_nprintf(s, 100, "Slots: %-3d\n", p->num_slots);
#endif
#ifdef LT_GPU
  if (p->gpu != NULL && p->gpu->is_gpu) {
    char *gpu_info = gpu_format_job_info(p);
    if (gpu_info != NULL) {
      fd_nprintf(s, (int)strlen(gpu_info) + 1, "%s", gpu_info);
      free(gpu_info);
    }
  }
#endif
  if (p->output_filename != NULL) {
    fd_nprintf(s, strlen(p->output_filename) + 30, "Ouput: %s\n", p->output_filename);
  } else {
    fd_nprintf(s, strlen(p->work_dir) + 30, "Workdir: %s\n", p->work_dir);
  }

  time_t g_boot_wallclock = p->info.boot_time;
  if (g_boot_wallclock == 0) {
    g_boot_wallclock = time(NULL) - get_monotonic_sec();
  }
  time_t ct = p->info.enqueue_time + g_boot_wallclock;
  fd_nprintf(s, 100, "Enqueue time: %s", ctime(&ct));
  ct = p->info.start_time + g_boot_wallclock;
  fd_nprintf(s, 100, "Start time: %s", ctime(&ct));
  if (p->info.pause_time != 0) {
    ct = p->info.pause_time + g_boot_wallclock;
    fd_nprintf(s, 100, "Pause time: %s", ctime(&ct));
  }
  if (p->state == FINISHED) {
    ct = p->info.end_time + g_boot_wallclock;
    fd_nprintf(s, 100, "End time: %s", ctime(&ct));
  }

  if (p->schedule_time > 0) {
      time_t boot = time(NULL) - get_monotonic_sec();
      time_t wall = p->schedule_time + boot;
      struct tm *tm = localtime(&wall);
      char datebuf[64];
      strftime(datebuf, sizeof(datebuf), "%c", tm);
      time_t left = p->schedule_time - get_monotonic_sec();
      if (left > 0) {
          time_repr_t dr = format_time(left);
          fd_nprintf(s, 100, "Schedule: %s (in %.2f%c)\n", datebuf, dr.value, dr.unit);
      } else {
          fd_nprintf(s, 100, "Schedule: %s (now)\n", datebuf);
      }
  }

  time_t t_wall = i64abs(p->wall_time);
  time_repr_t r = format_time(t_wall);
  fd_nprintf(s, 100, "Wall-time: %.4f %c\n----\n", r.value, r.unit);

  time_t t_work = get_work_time_by_job(p);
  if (t_work > 0) {
      r = format_time(t_work);
      fd_nprintf(s, 100, "Work time: %.4f %c\n", r.value, r.unit);
  }

  time_t t_pause = get_pause_time_by_job(p);
  time_t t_real = t_pause + t_work;
  if (t_real > 0) {
      r = format_time(t_pause);
      fd_nprintf(s, 100, "Pause time: %.4f %c\n", r.value, r.unit);
      r = format_time(t_real);
      fd_nprintf(s, 100, "Elapsed time: %.4f %c\n", r.value, r.unit);
  }

  /* Whole-job resource usage: CPU counters from the job cgroup (all MPI
   * ranks/children) and RSS from the low-frequency sampler. Live values are
   * read on demand for a running/paused job. The layout is one field per
   * group so new fields (cores, memory limit, ...) can be appended without
   * reflowing the terminal output:
   *
   *   Resource: Wall 6.0s | CPU 0.001s (0.0%)
   *     CPU: User 0.000s | Sys 0.000s
   *     RSS: Peak 0.12 | Avg 0.09 | Current 0.12 MiB
   *     VIRT: 2.7 MiB
   */
  {
    struct ResourceStats rs;

    resource_snapshot(p, &rs);
    if (resource_has_cpu(&rs) || resource_has_rss(&rs) || rs.wall_us > 0) {
      char wall[32];
      char cpu[64];

      if (rs.wall_us > 0)
        snprintf(wall, sizeof(wall), "%.1fs",
                 (double)rs.wall_us / 1000000.0);
      else
        snprintf(wall, sizeof(wall), "n/a");

      if (resource_has_cpu(&rs))
        snprintf(cpu, sizeof(cpu), "%.3fs (%.1f%%)",
                 (double)rs.cpu_total_us / 1000000.0,
                 resource_cpu_efficiency(&rs));
      else
        snprintf(cpu, sizeof(cpu), "n/a");

      fd_nprintf(s, 160, "Resource: Wall %s | CPU %s\n", wall, cpu);

      if (resource_has_cpu(&rs)) {
        fd_nprintf(s, 160, "  CPU: User %.3fs | Sys %.3fs\n",
                   (double)rs.cpu_user_us / 1000000.0,
                   (double)rs.cpu_sys_us / 1000000.0);
      } else {
        fd_nprintf(s, 160, "  CPU: not available (cgroup cpuacct/cpu.stat)\n");
      }

      if (resource_has_rss(&rs)) {
        char avg[32];

        if (rs.rss_samples > 0)
          snprintf(avg, sizeof(avg), "%.2f",
                   (double)resource_rss_avg_kb(&rs) / 1024.0);
        else
          snprintf(avg, sizeof(avg), "n/a");

        fd_nprintf(s, 160, "  RSS: Peak %.2f | Avg %s | Current %.2f MiB\n",
                   (double)rs.rss_peak_kb / 1024.0, avg,
                   (double)rs.rss_cur_kb / 1024.0);
      } else {
        fd_nprintf(s, 160, "  RSS: not available (no samples / no memory controller)\n");
      }

      /* VIRT is the main PID's virtual size: the cgroup has no VIRT counter.
       * It is sampled with RSS so a finished job can show the last value. */
      if (rs.virt_valid)
        fd_nprintf(s, 160, "  VIRT: %.1f MiB\n",
                   (double)rs.virt_kb / 1024.0);
    }
  }

  if (p->state == FINISHED) {
    struct Result *res = &(p->result);
    fd_nprintf(s, 100, "Error: %d Signal: %d Die: %d\n", res->errorlevel, res->signal, res->died_by_signal);
  }
}

void s_get_label(int s, int jobid) {
  struct Job *p = 0;
  char *label;

  if (jobid == -1) {
    size_t n = vec_size(&active_jobs);
    if (n > 0) p = (struct Job *)vec_get(&active_jobs, n - 1);
    if (p == 0) {
      n = vec_size(&finished_jobs);
      if (n > 0) p = (struct Job *)vec_get(&finished_jobs, n - 1);
    }
  } else {
    p = get_job(jobid);
  }

  if (p == 0) {
    snprintf(buff, 255, "[get_label] Job %i not finished or not running.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  if (p->label) {
    /* +2 for the copied label, the trailing newline and the NUL. Sizing this at
     * strlen+1 was an off-by-one (ASAN/FORTIFY catch it); the extra byte lands
     * in the unused tail of the malloc chunk, so it was not what killed the
     * server, but it is still a buffer overrun on every -a. */
    size_t n = strlen(p->label);
    label = (char *)malloc(n + 2);
    if (label == NULL) {
      error("Malloc for get_label(%i) failed.\n", p->jobid);
    }
    snprintf(label, n + 2, "%s\n", p->label);
  } else {
    label = "";
  }
  send_list_line(s, label);
  if (p->label) free(label);
}

void s_send_cmd(int s, int jobid) {
  struct Job *p = 0;
  char *cmd;

  if (jobid == -1) {
    size_t n = vec_size(&active_jobs);
    if (n > 0) p = (struct Job *)vec_get(&active_jobs, n - 1);
    if (p == 0) {
      n = vec_size(&finished_jobs);
      if (n > 0) p = (struct Job *)vec_get(&finished_jobs, n - 1);
    }
  } else {
    p = get_job(jobid);
  }

  if (p == 0) {
    /* Start with "Error:" so the client can map this to a non-zero exit
     * status (GET_CMD has no dedicated error message type). */
    snprintf(buff, 255, "Error: job %i not finished or not running.\n", jobid);
    send_list_line(s, buff);
    return;
  }
  /* Same sizing rule as s_get_label(): command + '\n' + NUL. */
  {
    size_t n = strlen(p->command);
    cmd = (char *)malloc(n + 2);
    if (cmd == NULL) {
      error("Malloc for show_cmd(%i) failed.\n", p->jobid);
    }
    snprintf(cmd, n + 2, "%s\n", p->command);
  }
  send_list_line(s, cmd);
  free(cmd);
}

void s_send_state(int s, int jobid) {
  struct Job *p = 0;

  if (jobid == -1) {
    size_t an = vec_size(&active_jobs);
    if (an > 0) {
      p = (struct Job *)vec_get(&active_jobs, an - 1);
    } else {
      size_t fn = vec_size(&finished_jobs);
      if (fn > 0) p = (struct Job *)vec_get(&finished_jobs, fn - 1);
    }
  } else {
    p = get_job(jobid);
  }

  if (p == 0) {
    snprintf(buff, 255, "The job %i cannot be stated.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  send_state(s, p);
}

void s_send_output(int s, int jobid, struct User *user,
                   const struct WorkTreeAuth *auth, int for_kill) {
  struct Job *p = 0;
  struct Msg m = default_msg();
  char wterr[256];

  if (jobid == -1) {
    if (busy_slots > 0) {
      if (vec_size(&active_jobs) == 0)
        error("Internal state WAITING, but no active job.");
      p = (struct Job *)vec_get(&active_jobs, 0);
    } else {
      size_t fn = vec_size(&finished_jobs);
      if (fn == 0) {
        send_list_line(s, "No jobs.\n");
        return;
      }
      p = (struct Job *)vec_get(&finished_jobs, fn - 1);
    }
  } else {
    p = get_job(jobid);
    if (p != 0 && p->state != RUNNING && p->state != FINISHED && p->state != SKIPPED
        && p->state != PAUSE && p->state != ABNORMAL)
      p = 0;
    /* Thaw PAUSEd jobs so signals can be delivered */
    if (p != 0 && p->state == PAUSE) {
      cgroups_thaw_job(p);
    }
  }

  if (p == 0) {
    if (jobid == -1)
      snprintf(buff, 255, "The last job has not finished or is not running.\n");
    else
      snprintf(buff, 255, "[s_send_output] Job %i not finished or not running.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  /* `-k` uses ASK_OUTPUT to learn the PID, so the work-tree check for the kill
   * operation has to live here. Plain reads (-c/-t/-o/-p) keep their historical
   * behaviour: the isolation rule protects operations, not visibility. */
  if (for_kill && !work_tree_job_allowed(p, user, auth, wterr, sizeof(wterr))) {
    send_list_line(s, wterr);
    return;
  }

  if (p->state == SKIPPED) {
    if (jobid == -1)
      snprintf(buff, 255, "The last job was skipped due to a dependency.\n");
    else
      snprintf(buff, 255, "Job %i was skipped due to a dependency.\n", jobid);
    send_list_line(s, buff);
    return;
  }

  m.type = ANSWER_OUTPUT;
  m.u.output.store_output = p->store_output;
  m.u.output.pid = p->pid;
  if (m.u.output.store_output && p->output_filename)
    m.u.output.ofilename_size = strlen(p->output_filename) + 1;
  else
    m.u.output.ofilename_size = 0;
  send_msg(s, &m);
  if (m.u.output.ofilename_size > 0)
    send_bytes(s, p->output_filename, m.u.output.ofilename_size);
}

void s_sort_jobs(void) {
  size_t n = vec_size(&active_jobs);
  vec_t running;
  vec_t other;
  vec_init(&running);
  vec_init(&other);

  for (size_t i = 0; i < n; i++) {
    struct Job *p = (struct Job *)vec_get(&active_jobs, i);
    if (p->state == RUNNING)
      vec_push(&running, p);
    else
      vec_push(&other, p);
  }

  vec_clear(&active_jobs);
  for (size_t i = 0; i < vec_size(&running); i++)
    vec_push(&active_jobs, vec_get(&running, i));
  for (size_t i = 0; i < vec_size(&other); i++)
    vec_push(&active_jobs, vec_get(&other, i));

  vec_destroy(&running);
  vec_destroy(&other);
}
