/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef MSG_H
#define MSG_H

#include "jobs.h"
#include "worktree.h"

/* v737: appended CLEAR_FINISHED_JOBS / ANSWER_CLEAR_FINISHED_JOBS for the
 *       separate --clear-finished-jobs action (preview counts, then confirmed
 *       deletion with work-tree tagged jobs handled separately). Protocol
 *       numbering only; the struct layout itself is unchanged.
 *
 * v736: appended RESET_SLOTS (root-only hub control: set the service-wide
 *       slot limit and requeue running jobs if they now exceed it). The struct
 *       layout itself is unchanged.
 *
 * v735: appended WAIT_STATE (client -> server: register a state-notification
 *       waiter) and STATE_CHANGED (server -> client: job state changed, or
 *       state < 0 when the job no longer exists). The struct layout itself is
 *       unchanged.
 *
 * v734: struct Msg gained the top-level `auth` block (work-tree tag, unlock
 *       credential and list flags) and NEWJOB carries the job's work-tree tag.
 *       The struct layout changed, so client and server must be the same build;
 *       an older peer is rejected by the version check.
 *
 * v733: RUNJOB may be followed by "NAME=VALUE\n" --setenv lines
 *       (m.u.runjob.env_size); ANSWER_STATE carries m.u.state_info.failed.
 *       A pre-733 client would desync on the trailing RUNJOB bytes, so it must
 *       fail the version check instead. */
enum { CMD_LEN = 500 };
#ifdef LT_GPU
/* v738 (GPU build): NEWJOB carries a trailing GPU request string and the LIST
 * payload carries the --gpu-detail flag. The GPU and CPU builds have different
 * struct layouts, so they use different protocol versions and reject each
 * other cleanly. */
#define LT_PROTOCOL_VERSION 738
#else
#define LT_PROTOCOL_VERSION 737
#endif
enum { PROTOCOL_VERSION = LT_PROTOCOL_VERSION };

enum MsgTypes {
  KILL_SERVER,
  NEWJOB,
  NEWJOB_OK,
  RUNJOB,
  RUNJOB_OK,
  ENDJOB,
  LIST,
  LIST_ALL,
  LIST_LINE,
  REFRESH_USERS,
  HOLD_JOB,
  CONT_JOB,
  LOCK_SERVER,
  UNLOCK_SERVER,
  SUSPEND_USER,
  RESUME_USER,
  CLEAR_FINISHED,
  ASK_OUTPUT,
  ANSWER_OUTPUT,
  REMOVEJOB,
  REMOVEJOB_OK,
  REMOVEJOB_NOK,
  WAITJOB,
  WAIT_RUNNING_JOB,
  WAITJOB_OK,
  URGENT,
  URGENT_OK,
  GET_STATE,
  ANSWER_STATE,
  SWAP_JOBS,
  SWAP_JOBS_OK,
  INFO,
  INFO_DATA,
  SET_MAX_SLOTS,
  GET_MAX_SLOTS,
  GET_MAX_SLOTS_OK,
  GET_VERSION,
  VERSION,
  NEWJOB_NOK,
  NEWJOB_PID_NOK,
  COUNT_RUNNING,
  GET_LABEL,
  ADD_WTIME,
  REQUEUE_JOB,
  LAST_ID,
  KILL_ALL,
  GET_CMD,
  /* Reserved: the legacy --get-logdir/--set-logdir messages are gone. Keep
   * the numbering stable so clients and servers from the same build agree. */
  MSG_RESERVED_LOGDIR_GET,
  MSG_RESERVED_LOGDIR_SET,
  GET_ENV,
  SET_ENV,
  UNSET_ENV,
  ERROR_INFO,
  FIND_PID,
  FIND_PID_RESULT,
  RECONNECT,
  RECONNECT_OK,
  ENDJOB_OK,
  BIND_ON,
  BIND_OFF,
  /* Ask the server for this caller's unlock credential. The answer is a
   * LIST_LINE. Added in v734; appended so older numbering stays stable. */
  GET_CREDENTIAL,
  /* Standalone --unlock-tag action: remove the work-tree tag from one job.
   * Added in v734; the answer is a LIST_LINE. */
  UNLOCK_TAG,
  /* --wait-time notification channel. WAIT_STATE asks the server to send
   * STATE_CHANGED messages for one job on this connection (starting with the
   * current state). STATE_CHANGED carries m.jobid and m.u.state_info; a
   * negative state means the job is no longer in the task lists. Added v735. */
  WAIT_STATE,
  STATE_CHANGED,
  /* Root-only hub control --reset-slots N: set the service-wide slot limit
   * (N >= 0) and requeue running jobs as needed to fit the new limit. Uses
   * m.u.max_slots. Added v736; appended so older numbering stays stable. */
  RESET_SLOTS,
  /* Separate --clear-finished-jobs action: the client first asks for preview
   * counts (confirm=0), prompts when the caller is a non-root user and there
   * are work-tree tagged finished jobs, then asks again with confirm=1 to
   * delete. ANSWER_CLEAR_FINISHED_JOBS carries the counts. Added v737. */
  CLEAR_FINISHED_JOBS,
  ANSWER_CLEAR_FINISHED_JOBS,
};

enum ListFormat { DEFAULT, JSON, TAB };

struct Msg {
  enum MsgTypes type;
  int jobid;
  /* Work-tree authorization data, valid for job-operation requests and for
   * NEWJOB (where `work_tree` is the tag to assign). Kept outside the union so
   * every request type can read it without aliasing other fields. */
  struct {
    char work_tree[LT_WORK_TREE_MAX];   /* --work-tree value / NEWJOB tag */
    char credential[LT_CREDENTIAL_MAX]; /* --unlock-tag credential */
    int unlock;   /* 1 = --unlock-tag was given */
    int for_kill; /* ASK_OUTPUT: request originated from `-k` */
  } auth;
  union {
    struct {
      int command_size;
      int command_size_strip;
      int path_size;
      int store_output;
      int should_keep_finished;
      int label_size;
      int env_size;
      int depend_on_size;
      int wait_enqueuing;
      int num_slots;
      int no_cpu_binding;
      int taskpid;
      time_t start_time;
      int64_t wall_time;
      int64_t schedule_time;
#ifdef LT_GPU
      int gpu_spec_size; /* trailing NUL-terminated -g spec after env */
#endif
    } newjob;
    struct {
      int ofilename_size;
      int store_output;
      pid_t pid;
    } output;
    struct Result result;
    int size;
    enum Jobstate state;
    /* ANSWER_STATE payload. `state` stays first so that a client which only
     * knows the old layout still reads the enum correctly at offset 0; the
     * extra flag tells newer clients to render FINISHED as "failed". */
    struct {
      enum Jobstate state;
      int failed;
    } state_info;
    struct {
      int jobid1;
      int jobid2;
    } swap;
    int last_errorlevel;
    int max_slots;
    int version;
    int count_running;
    char *label;
    struct {
      int term_width;
      enum ListFormat list_format;
#ifdef LT_GPU
      int gpu_detail; /* 1 = include --gpu-detail lines */
#endif
    } list;
    struct {
      pid_t pid;
      int deep;
    } find_pid;
    struct {
      time_t real_sec;
      time_t user_sec;
      time_t system_sec;
      time_t pause_duration;
      time_t start_time;
      time_t enqueue_time;
      time_t end_time;
      int num_slots;
    } finish_info;
    struct {
      pid_t pid;
    } reconnect;
    /* RUNJOB payload. `last_errorlevel` stays first (offset 0) so old clients
     * keep reading it correctly; env_size is the byte count of the
     * "NAME=VALUE\n" lines that follow the message (--setenv variables the
     * server wants the job environment to carry). It must be a struct member:
     * a bare union member would alias last_errorlevel. */
    struct {
      int last_errorlevel;
      int env_size;
    } runjob;
    struct {
      int confirm;       /* request: 0 = preview counts, 1 = delete */
      int clear_tagged;  /* request: 1 allows deleting tagged own jobs */
      int total;         /* response: finished jobs in scope */
      int tagged;        /* response: tagged jobs in scope */
      int cleared;       /* response: jobs actually deleted */
    } clear_finished_jobs;
  } u;
};

/* msg.c */
int send_bytes(int fd, const char *data, int bytes);
int recv_bytes(int fd, char *data, int bytes);
void send_msg(int fd, const struct Msg *m);
int recv_msg(int fd, struct Msg *m);
void send_ints(int fd, const int *data, int num);
int *recv_ints(int fd, int *num);

#endif /* MSG_H */
