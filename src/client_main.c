/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <errno.h>
#include <getopt.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h> // time()
#include <unistd.h>

#include "defaults.h"
#include "main.h"
#include "version.h"
#include "user.h"
#include "utils.h"
#include "runtime_limit.h"
#include "error.h"
#include "sockpath.h"
#include "client.h"
#include "server.h"
#include "signals.h"

int client_uid;
const int MAX_LEN = 1024 * 10;
extern char *optarg;
extern int optind, opterr, optopt;

/* Globals for the environment of getopt */
static char getopt_env[20] = "POSIXLY_CORRECT=YES";
static char *old_getopt_env;

static char version[1024];

static void init_version() {
  char *lt_version = LT_MAKE_STR(LT_VERSION);
  sprintf(version,
          "LocalTasker %s - a multi-user job scheduler like slurm.\n"
          "Build: cgroups " LT_MAKE_STR(LT_CG_VARIANT)
          ", cpu-bind " LT_MAKE_STR(LT_BIND_VARIANT)
          ", gpu " LT_MAKE_STR(LT_GPU_VARIANT) ", " LT_BUILD_KIND "\n"
          "Copyright (C) 2007-%d  Kylin JIANG - Duc Nguyen - Lluis Batlle i "
          "Rossell\n",
          lt_version, 2026);
}

void get_command(int index, int argc, char **argv) {
  command_line.command.array = &(argv[index]);
  command_line.command.num = argc - index;
}

char *get_tmp() {
  const char *tmpFolder = getenv("TMPDIR");
  if (tmpFolder == NULL) {
    tmpFolder = "/tmp/";
  }
  const char *fileNameFormat = "lt_out.%06d";
  const int folderLength = strlen(tmpFolder);
  const int maxFileNameLength = folderLength + strlen(fileNameFormat) + 10;

  char *fileName2 = (char *)malloc(maxFileNameLength * sizeof(char));

  if (fileName2 == NULL) {
    fprintf(stderr, "Error: memory allocation failed in get_tmp().\n");
    return NULL;
  }

  /* Every `local-tasker` invocation is a separate process: seeding rand() with
   * time(NULL) gave all jobs submitted within the same second the very same
   * filename, so their outputs overwrote each other. Mix in the pid and the
   * sub-second clock to make the name unique. */
  {
    struct timespec ts;
    unsigned long long seed;
    int finalRandomNumber;

    clock_gettime(CLOCK_REALTIME, &ts);
    seed = ((unsigned long long)getpid() << 32)
         ^ (unsigned long long)ts.tv_sec
         ^ (unsigned long long)ts.tv_nsec;
    seed ^= seed >> 33;
    seed *= 0xff51afd7ed558ccdULL;
    seed ^= seed >> 33;
    finalRandomNumber = (int)(seed % 100000ULL);

    snprintf(fileName2, maxFileNameLength, "%s/lt_out.%d", tmpFolder,
             finalRandomNumber);
  }
  printf("save to %s\n", fileName2);
  return fileName2;
}

static int get_two_jobs(const char *str, int *j1, int *j2) {
  char tmp[50];
  char *tmp2;

  if (strlen(str) >= 50)
    return 0;
  strcpy(tmp, str);

  tmp2 = strchr(tmp, '-');
  if (tmp2 == NULL)
    return 0;

  /* We change the '-' to '\0', so we have a delimiter,
   * and we can access the two strings for the ids */
  *tmp2 = '\0';
  /* Skip the '\0', and point tmp2 to the second id */
  ++tmp2;

  *j1 = atoi(tmp);
  *j2 = atoi(tmp2);
  return 1;
}

int strtok_int(char *str, char *delim, int *ids) {
  int count = 0;
  char *ptr = strtok(str, delim);
  while (ptr != NULL) {
    ids[count++] = atoi(ptr);
    ptr = strtok(NULL, delim);
  }
  return count;
}

/* --wait-time is accepted both before the command and after it (e.g.
 * `lt sleep 10 --wait-time 300`). POSIXLY_CORRECT makes getopt stop at the
 * first non-option word, so pull this one option out of argv before getopt
 * runs; everything after `--` is left untouched for the command. */
static void set_wait_time(const char *value) {
  int64_t t;
  if (value == NULL || value[0] == '\0' || parse_time(value, &t) != 0 || t < 0)
    error("Error: invalid duration '%s' for --wait-time (examples: 30, 30s, 5m).\n",
          value != NULL ? value : "");
  if (command_line.has_wait_time)
    error("Error: --wait-time was given more than once.\n");
  command_line.has_wait_time = 1;
  command_line.wait_time = t;
}

static void extract_wait_time(int *argc, char **argv) {
  int write = 1;
  int stop = 0;
  for (int read = 1; read < *argc; read++) {
    char *a = argv[read];
    if (!stop && strcmp(a, "--") == 0) {
      stop = 1;
      argv[write++] = a;
      continue;
    }
    if (!stop && strcmp(a, "--wait-time") == 0) {
      if (read + 1 >= *argc)
        error("Error: Option --wait-time requires an argument.\n");
      set_wait_time(argv[++read]);
      continue;
    }
    if (!stop && strncmp(a, "--wait-time=", 12) == 0) {
      set_wait_time(a + 12);
      continue;
    }
    argv[write++] = a;
  }
  *argc = write;
  argv[write] = NULL;
}

static struct option longOptions[] = {
    {"get-label", required_argument, NULL, 'a'},
    {"add-wtime", required_argument, NULL, 0},
    {"count-running", no_argument, NULL, 'R'},
    {"help", no_argument, NULL, 0},
    {"serialize", required_argument, NULL, 'M'},
    {"last-queue-id", no_argument, NULL, 'q'},
    {"full-cmd", required_argument, NULL, 'F'},
    {"getenv", required_argument, NULL, 0},
    {"setenv", required_argument, NULL, 0},
    {"unsetenv", required_argument, NULL, 0},
    {"suspend", optional_argument, NULL, 0},
    {"resume", optional_argument, NULL, 0},
    {"pause", required_argument, NULL, 0},
    {"cont", required_argument, NULL, 0},
    {"requeue", required_argument, NULL, 0},
    {"lock-lt", no_argument, NULL, 0},
    {"unlock-lt", no_argument, NULL, 0},
    {"daemon", no_argument, NULL, 0},
    {"only-daemon", no_argument, NULL, 0},
    {"tmp", no_argument, NULL, 0},
    {"jobid", required_argument, NULL, 'J'},
    {"check-daemon", no_argument, NULL, 0},
    {"no-bind", no_argument, NULL, 0},
    {"no-bind-defrag", no_argument, NULL, 0},
    {"n-retry", required_argument, NULL, 0},
    {"wtime", required_argument, NULL, 0},
    {"find-by-pid", required_argument, NULL, 0},
    {"at", required_argument, NULL, 0},
    {"on-finish", required_argument, NULL, 0},
    {"start-service", no_argument, NULL, 0},
    {"gpu", required_argument, NULL, 'g'},
    {"gpu-detail", no_argument, NULL, 0},
    {"work-tree", required_argument, NULL, 0},
    /* optional_argument: root may write --unlock-tag alone; a non-root user
     * supplies the credential as --unlock-tag=<credential> (see the check
     * after option parsing). */
    {"unlock-tag", optional_argument, NULL, 0},
    {"show-credential", no_argument, NULL, 0},
    {"clear-finished-jobs", no_argument, NULL, 0},
    {NULL, 0, NULL, 0}};

void parse_opts(int argc, char **argv) {
  int c;
  int res;
  int optionIdx = 0;

  extract_wait_time(&argc, argv);

  /* Parse options */
  while (1) {
    c = getopt_long(
        argc, argv,
        ":AXRTVhKzClnfeBa:F:t:c:o:p:w:k:r:u:s:U:qi:N:J:L:dS:D:W:O:M:g:",
        longOptions, &optionIdx);

    if (c == -1)
      break;

    switch (c) {
    case 0:
      if (strcmp(longOptions[optionIdx].name, "daemon") == 0) {
        command_line.request = c_DAEMON;
      } else if (strcmp(longOptions[optionIdx].name, "only-daemon") == 0) {
        command_line.request = c_ONLY_DAEMON;
        command_line.only_daemon = 1;
      } else if (strcmp(longOptions[optionIdx].name, "tmp") == 0) {
        command_line.outfile = get_tmp();
      } else if (strcmp(longOptions[optionIdx].name, "check-daemon") == 0) {
        command_line.request = c_CHECK_DAEMON;
        command_line.need_server = 0;
      } else if (strcmp(longOptions[optionIdx].name, "help") == 0) {
        command_line.request = c_SHOW_HELP;
      } else if (strcmp(longOptions[optionIdx].name, "get-label") == 0) {
        command_line.request = c_GET_LABEL;
        command_line.jobid = str2int64(optarg);
      } else if (strcmp(longOptions[optionIdx].name, "add-wtime") == 0) {
        command_line.request = c_ADD_WTIME;
        if (parse_time(optarg, &command_line.wall_time) != 0) {
          fprintf(stderr, "Error: invalid duration '%s' for --add-wtime (examples, 30s, 3.4m, 1.5H, 2d).\n", optarg);
          exit(EXIT_FAILURE);
        }
      } else if (strcmp(longOptions[optionIdx].name, "pause") == 0) {
        command_line.request = c_HOLD_JOB;
        command_line.jobid = str2int64(optarg);
      } else if (strcmp(longOptions[optionIdx].name, "cont") == 0) {
        command_line.request = c_CONT_JOB;
        command_line.jobid = str2int64(optarg);
      } else if (strcmp(longOptions[optionIdx].name, "requeue") == 0) {
        command_line.request = c_REQUEUE_JOB;
        command_line.jobid = str2int64(optarg);
      } else if (strcmp(longOptions[optionIdx].name, "lock-lt") == 0) {
        command_line.request = c_LOCK_SERVER;
      } else if (strcmp(longOptions[optionIdx].name, "unlock-lt") == 0) {
        command_line.request = c_UNLOCK_SERVER;
      } else if (strcmp(longOptions[optionIdx].name, "suspend") == 0) {
        command_line.request = c_SUSPEND_USER;
        command_line.label = optarg; /* reuse this var */
      } else if (strcmp(longOptions[optionIdx].name, "resume") == 0) {
        command_line.request = c_RESUME_USER;
        command_line.label = optarg; /* reuse this var */
      } else if (strcmp(longOptions[optionIdx].name, "getenv") == 0) {
        command_line.request = c_GET_ENV;
        command_line.label = optarg; /* reuse this var */
      } else if (strcmp(longOptions[optionIdx].name, "setenv") == 0) {
        command_line.request = c_SET_ENV;
        command_line.label = optarg; /* reuse this var */
      } else if (strcmp(longOptions[optionIdx].name, "unsetenv") == 0) {
        command_line.request = c_UNSET_ENV;
        command_line.label = optarg; /* reuse this var */
      } else if (strcmp(longOptions[optionIdx].name, "full-cmd") == 0) {
        command_line.request = c_SHOW_CMD;
        if (optarg != NULL) {
          command_line.jobid = str2int64(optarg);
        } else {
          command_line.jobid = -1;
        }
      } else if (strcmp(longOptions[optionIdx].name, "find-by-pid") == 0) {
        command_line.request = c_FIND_PID;
        command_line.taskpid = str2int64(optarg);
        if (command_line.taskpid <= 0) {
          error("Error: invalid PID '%s' for --find-by-pid.\n", optarg);
        }
      } else if (strcmp(longOptions[optionIdx].name, "wtime") == 0) {
        if (parse_time(optarg, &command_line.wall_time) != 0) {
          error("Error: invalid duration '%s' for --wtime (examples, 30s, 3.4m, 1.5H, 2d).\n", optarg);
        }
      } else if (strcmp(longOptions[optionIdx].name, "at") == 0) {
        if (parse_schedule(optarg, &command_line.schedule_time) != 0)
            error("Error: invalid schedule '%s' for --at (e.g. +5m, 14:00, 2025-06-01 14:00)\n", optarg);
      } else if (strcmp(longOptions[optionIdx].name, "on-finish") == 0) {
        command_line.on_finish_cmd = optarg;
      } else if (strcmp(longOptions[optionIdx].name, "start-service") == 0) {
        command_line.start_service = 1;
      } else if (strcmp(longOptions[optionIdx].name, "no-bind") == 0) {
        command_line.no_cpu_binding = 1;
      } else if (strcmp(longOptions[optionIdx].name, "no-bind-defrag") == 0) {
        command_line.no_bind_defrag = 1;
      } else if (strcmp(longOptions[optionIdx].name, "n-retry") == 0) {
        command_line.n_retry = str2int64(optarg);
        if (command_line.n_retry < 0)
          command_line.n_retry = 0;
      } else if (strcmp(longOptions[optionIdx].name, "work-tree") == 0) {
        if (optarg == NULL || optarg[0] == '\0'
            || !work_tree_tag_valid(optarg)) {
          error("Error: invalid --work-tree tag '%s' (1..%d bytes, no "
                "whitespace or control characters).\n",
                optarg != NULL ? optarg : "", LT_WORK_TREE_MAX - 1);
        }
        command_line.work_tree = optarg;
      } else if (strcmp(longOptions[optionIdx].name, "unlock-tag") == 0) {
        /* Standalone action: refuse to combine it with another command. If
         * --unlock-tag comes first, the other action overwrites `request` and
         * the post-parse check catches it. */
        if (command_line.request != c_LIST)
          error("Error: --unlock-tag is a standalone command and cannot be "
                "combined with other actions.\n");
        command_line.request = c_UNLOCK_TAG;
        command_line.unlock_tag = 1;
        command_line.unlock_credential = optarg;
      } else if (strcmp(longOptions[optionIdx].name, "show-credential") == 0) {
        command_line.request = c_SHOW_CREDENTIAL;
      } else if (strcmp(longOptions[optionIdx].name, "clear-finished-jobs") == 0) {
        command_line.request = c_CLEAR_FINISHED_JOBS;
      } else if (strcmp(longOptions[optionIdx].name, "gpu-detail") == 0) {
#ifdef LT_GPU
        command_line.gpu_detail = 1;
#else
        error("Error: this LocalTasker build has no GPU support "
              "(rebuild with GPU=1)\n");
#endif
      } else {
        error("Error: invalid option %s", longOptions[optionIdx].name);
      }
      break;
    case 'K':
      command_line.request = c_KILL_SERVER;
      command_line.should_go_background = 0;
      break;
    case 'T':
      command_line.request = c_KILL_ALL;
      break;
    case 'X':
      command_line.request = c_REFRESH_USER;
      break;
    case 'k':
      printf("c_KILL_JOB = %s\n", optarg);
      command_line.request = c_KILL_JOB;
      command_line.jobid = str2int64(optarg);
      break;
    case 'r':
      command_line.request = c_REMOVEJOB;
      command_line.jobid = str2int64(optarg);
      break;
    case 'l':
      command_line.request = c_LIST;
      break;
    case 'A':
      command_line.request = c_LIST_ALL;
      break;
    case 'h':
      command_line.request = c_SHOW_HELP;
      break;
    case 'd':
      command_line.depend_on = (int *)malloc(sizeof(int));
      command_line.depend_on_size = 1;
      command_line.depend_on[0] = -1;
      break;
    case 'V':
      command_line.request = c_SHOW_VERSION;
      break;
    case 'C':
      command_line.request = c_CLEAR_FINISHED;
      break;
    case 'c':
      command_line.request = c_CAT;
      command_line.jobid = str2int64(optarg);
      break;
    case 'o':
      command_line.request = c_SHOW_OUTPUT_FILE;
      command_line.jobid = str2int64(optarg);
      break;
    case 'O':
      command_line.logfile = optarg;
      break;
    case 'n':
      command_line.store_output = 0;
      break;
    case 'L':
      command_line.label = optarg;
      break;
    case 'z':
      command_line.gzip = 1;
      break;
    case 'f':
      command_line.should_go_background = 0;
      break;
    case 'e':
      command_line.stderr_apart = 1;
      break;
    case 't':
      command_line.request = c_TAIL;
      command_line.jobid = str2int64(optarg);
      break;
    case 'p':
      command_line.request = c_SHOW_PID;
      command_line.jobid = str2int64(optarg);
      break;
    case 'i':
      command_line.request = c_INFO;
      command_line.jobid = str2int64(optarg);
      break;
    case 'q':
      command_line.request = c_LAST_ID;
      break;
    case 'a':
      command_line.request = c_GET_LABEL;
      command_line.jobid = str2int64(optarg);
      break;
    case 'F':
      command_line.request = c_SHOW_CMD;
      command_line.jobid = str2int64(optarg);
      break;
    case 'N':
      command_line.num_slots = str2int64(optarg);
      /* A zero-slot job would satisfy every `busy + n > max` comparison and
       * silently bypass the per-user slot quota. The server still normalises
       * this for old clients, but a new client must be rejected here. */
      if (command_line.num_slots < 1) {
        error("Error: -N requires a positive number of slots (got %d).\n",
              command_line.num_slots);
      }
      break;
    case 'J':
      command_line.jobid = str2int64(optarg);
      if (command_line.jobid < 0)
        command_line.jobid = 0;
      break;
    /*
    case 'Z':
      command_line.taskpid = str2int64(optarg);
      if (command_line.taskpid <= 0)
        command_line.taskpid = 0;
      else {
        char cmd[256], out[256] = "";
        snprintf(cmd, sizeof(cmd), "readlink -f /proc/%d/fd/1",
    command_line.taskpid); linux_cmd(cmd, out, sizeof(out));

        printf("outfile: %s\n", out);
        if (strlen(out) == 0) {
          printf("PID: %d is dead\n", command_line.taskpid);
          return;
        }
      }
      break;
    */
    case 'w':
      command_line.request = c_WAITJOB;
      command_line.jobid = str2int64(optarg);
      break;
    case 'u':
      command_line.request = c_URGENT;
      command_line.jobid = str2int64(optarg);
      break;
    case 's':
      command_line.request = c_GET_STATE;
      command_line.jobid = str2int64(optarg);
      break;
    case 'S':
      command_line.request = c_SET_MAX_SLOTS;
      command_line.max_slots = str2int64(optarg);
      if (command_line.max_slots < 1) {
        error("Error: at least one slot must be specified.\n");
      }
      break;
    case 'D':
      command_line.depend_on = (int *)malloc(strlen(optarg) * sizeof(int));
      command_line.depend_on_size =
          strtok_int(optarg, ",", command_line.depend_on);
      break;
    case 'W':
      command_line.depend_on = (int *)malloc(strlen(optarg) * sizeof(int));
      command_line.depend_on_size =
          strtok_int(optarg, ",", command_line.depend_on);
      command_line.require_elevel = 1;
      break;
    case 'U':
      command_line.request = c_SWAP_JOBS;
      res = get_two_jobs(optarg, &command_line.jobid, &command_line.jobid2);
      if (!res) {
        error("Error: Invalid <id-id> format for -U: %s.\n", optarg);
      }
      if (command_line.jobid == command_line.jobid2) {
        error("Error: The two Jobids in -U <id-id> must be different.\n");
      }
      break;
    case 'B':
      /* I picked 'B' quite at random among the letters left */
      command_line.wait_enqueuing = 0;
      break;
    case 'g':
#ifdef LT_GPU
      if (command_line.gpu_spec != NULL)
        error("Error: -g/--gpu was given more than once.\n");
      command_line.gpu_spec = optarg;
#else
      error("Error: this LocalTasker build has no GPU support "
            "(rebuild with GPU=1)\n");
#endif
      break;
    case 'R':
      command_line.request = c_COUNT_RUNNING;
      break;
    case 'M':
      command_line.request = c_LIST;

      if (strcmp(optarg, "default") == 0)
        command_line.list_format = DEFAULT;
      else if (strcmp(optarg, "json") == 0)
        command_line.list_format = JSON;
      else if (strcmp(optarg, "tab") == 0)
        command_line.list_format = TAB;
      else {
        error("Error: Invalid argument for option -M or --tab: %s.\n", optarg);
      }
      break;
    case ':':
      switch (optopt) {
      case 't':
        command_line.request = c_TAIL;
        command_line.jobid = -1; /* This means the 'last' job */
        break;
      case 'c':
        command_line.request = c_CAT;
        command_line.jobid = -1; /* This means the 'last' job */
        break;
      case 'o':
        command_line.request = c_SHOW_OUTPUT_FILE;
        command_line.jobid = -1; /* This means the 'last' job */
        break;
      case 'p':
        command_line.request = c_SHOW_PID;
        command_line.jobid = -1; /* This means the 'last' job */
        break;
      case 'i':
        command_line.request = c_INFO;
        command_line.jobid = -1; /* This means the 'last' job */
        break;
      case 'r':
        command_line.request = c_REMOVEJOB;
        command_line.jobid = -1; /* This means the 'last'
                                    added job */
        break;
      case 'w':
        command_line.request = c_WAITJOB;
        command_line.jobid = -1; /* This means the 'last'
                                    added job */
        break;
      case 'u':
        command_line.request = c_URGENT;
        command_line.jobid = -1; /* This means the 'last'
                                    added job */
        break;
      case 's':
        command_line.request = c_GET_STATE;
        command_line.jobid = -1; /* This means the 'last'
                                    added job */
        break;
      case 'k':
        command_line.request = c_KILL_JOB;
        command_line.jobid = -1; /* This means the 'last' job */
        break;
      case 'S':
        command_line.request = c_GET_MAX_SLOTS;
        break;
      case 'a':
        command_line.request = c_GET_LABEL;
        command_line.jobid = -1;
        break;
      case 'F':
        command_line.request = c_SHOW_CMD;
        command_line.jobid = -1;
        break;
      case 'M':
        command_line.request = c_LIST;
        command_line.list_format = DEFAULT;
        break;
      default:
        error("Error: Option -%c requires an argument.\n", optopt);
      }
      break;
    case '?':
      if (optopt != 0)
        error("Error: Unknown option -%c.\n", optopt);
      error("Error: Unknown option %s.\n", argv[optind - 1]);
    }
  }

  command_line.command.num = 0;

  /* if the request is still the default option...
   * (the default values should be centralized) */
  if (optind < argc && command_line.request == c_LIST) {
    command_line.request = c_QUEUE;
    get_command(optind, argc, argv);
    /* The uppercase '-E' option (separate stderr) is not supported; the
     * lowercase '-e', placed before the command, is the supported spelling.
     * Arguments after the command are not parsed by getopt, so a trailing
     * '-E' there would be passed to the command silently (and broke the job
     * with exit 127). Reject that case explicitly; '--' always disables this
     * check, and a '-E' in the middle of a command line is left to the
     * command itself (e.g. "local-tasker grep -E pattern file"). */
    if (command_line.command.num > 0 && optind > 0 &&
        strcmp(argv[optind - 1], "--") != 0 &&
        strcmp(command_line.command.array[command_line.command.num - 1],
               "-E") == 0) {
      error("Error: Option -E is not supported; use the lowercase -e before "
            "the command for separate stderr, or '--' to pass -E to the "
            "command.\n");
    }
    // check_length
    int n_len = 0;
    for (size_t i = 0; i < command_line.command.num; i++)
    {
      n_len += strnlen(command_line.command.array[i], 1024);
    }
    if (n_len > MAX_LEN) {
      error("too long command: %d chars, max %d", n_len, MAX_LEN);
    }
    
  }

  /* --unlock-tag is a standalone command: it only removes the job's work-tree
   * tag, so it must not be mixed with --pause/-r/-k/... */
  if (command_line.unlock_tag && command_line.request != c_UNLOCK_TAG) {
    error("Error: --unlock-tag is a standalone command and cannot be combined "
          "with other actions.\n");
  }
  if (command_line.request == c_UNLOCK_TAG) {
    /* The job id is the positional argument:
     *   local-tasker --unlock-tag <jobid>                  (root)
     *   local-tasker --unlock-tag=<credential> <jobid>     (other users) */
    if (optind < argc) {
      command_line.jobid = str2int64(argv[optind]);
      optind++;
    }
    if (optind < argc) {
      error("Error: --unlock-tag takes exactly one job id (unexpected '%s').\n",
            argv[optind]);
    }
    if (command_line.jobid <= 0) {
      error("Error: --unlock-tag requires a job id, for example:\n"
            "       local-tasker --unlock-tag <jobid>\n");
    }
    if (getuid() != 0
        && (command_line.unlock_credential == NULL
            || command_line.unlock_credential[0] == '\0')) {
      error("Error: --unlock-tag requires your credential: "
            "local-tasker --unlock-tag=<credential> <jobid>\n"
            "       `local-tasker --show-credential` prints it.\n");
    }
  }
  if (command_line.unlock_credential != NULL
      && !work_tree_credential_valid(command_line.unlock_credential)) {
    error("Error: invalid --unlock-tag credential (1..%d bytes, no control "
          "characters).\n", LT_CREDENTIAL_MAX - 1);
  }

  /* --wait-time only extends the submit action or the explicit -J <id> wait
   * form; it is not a standalone action and does not change other options. */
  if (command_line.has_wait_time) {
    if (command_line.request == c_LIST && optind < argc)
      command_line.request = c_QUEUE; /* already handled above, safety */
    if (command_line.request == c_LIST) {
      if (command_line.jobid <= 0)
        error("Error: --wait-time requires a command or -J <jobid>.\n");
      command_line.request = c_WAIT_TIME;
    } else if (command_line.request != c_QUEUE) {
      error("Error: --wait-time can only be used when submitting a job or "
            "with -J <jobid>.\n");
    }
  }

#ifdef LT_GPU
  if (command_line.gpu_spec != NULL && command_line.request != c_QUEUE) {
    error("Error: -g/--gpu can only be used when submitting a job.\n");
  }
#endif

  command_line.linux_cmd = charArray_string(argc, argv);

  if (command_line.request != c_SHOW_HELP &&
      command_line.request != c_SHOW_VERSION)
    command_line.need_server = 1;

  if (!command_line.store_output && !command_line.should_go_background)
    command_line.should_keep_finished = 0;
}

static void fill_first_3_handles() {
  int tmp_pipe1[2];
  int tmp_pipe2[2];
  /* This will fill handles 0 and 1 */
  pipe(tmp_pipe1);
  /* This will fill handles 2 and 3 */
  pipe(tmp_pipe2);

  close(tmp_pipe2[1]);
}

static void go_background() {
  int pid;
  pid = fork();

  switch (pid) {
  case -1:
    error("fork failed");
    break;
  case 0:
    close(0);
    close(1);
    close(2);
    /* This is a weird thing. But we will later want to
     * allocate special files to the 0, 1 or 2 fds. It's
     * almost impossible, if other important things got
     * allocated here. */
    fill_first_3_handles();
    setsid();
    break;
  default:
    exit(EXIT_SUCCESS);
  }
}

static void print_help(const char *cmd) {
  puts(version);
  printf("\nusage: %s [action] [-nfd] [-L <lab>] [-D <id>] [cmd...]\n\n", cmd);
  printf("Environment Variables:\n");
  printf("  LT_SOCKET        : Unix socket path (default: $TMPDIR/socket-lt.root)\n");
  printf("  LT_SERVER_BIN    : Path to the local-taskerhub server binary (auto-launch)\n");
  printf("  LT_ENV           : Command to gather job info during enqueue\n");
  printf("  LT_ONFINISH      : Default on-finish command (overridden by --on-finish)\n");
  printf("  LT_SAVELIST      : Crash recovery file for job list\n");
  printf("  TMPDIR           : Temporary Output files directory\n");
  printf("  Server settings are NOT environment variables -- they come from\n");
  printf("  config.ini (LT_SERVICE_NAME, LT_SLOTS, LT_MAX_WALL_TIME, LT_FIRST_JOBID,\n");
  printf("  LT_LOGFILE_PATH, LT_SQLITE_PATH, LT_MAXFINISHED, LT_MAXCONN and the\n");
  printf("  [user:NAME] limits). The hub reads it at startup; see ./config.ini.example.\n");

  printf("\nLong option actions:\n");
  printf("  --getenv [var]              Get server environment variable\n");
  printf("  --setenv [var]              Set server environment flag\n");
  printf("  --unsetenv [var]            Remove server environment flag\n");
  printf("  --get-label, -a [id]        Show job label (last added if unspecified)\n");
  printf("  --full-cmd, -F [id]         Show full command (last added if unspecified)\n");
  printf("  --check-daemon              Verify daemon status\n");
  printf("  --count-running, -R         Count running jobs\n");
  printf("  --last-queue-id, -q         Show last added job ID\n");
  printf("  --serialize, -M [fmt]       Export job list (default/json/tab)\n");
  printf("                              Use -M json -J <id> for single job JSON\n");
  printf("  --tmp                       Store logs in tmp folder\n");
  printf("  --pause [id]                Pause specified job\n");
  printf("  --cont [id]                 Resume paused job\n");
  printf("  --requeue [id]              Requeue a running/paused job (move to tail)\n");
  printf("  --work-tree [tag]           Submit/list/operate inside this work-tree\n");
  printf("                              (list without it shows every job)\n");
  printf("  --unlock-tag[=credential] <id>\n");
  printf("                              Remove the job's work-tree tag (standalone;\n");
  printf("                              root may omit the credential)\n");
  printf("  --show-credential           Print this user's --unlock-tag credential\n");
  printf("  --clear-finished-jobs       Clear finished jobs (own jobs for a normal\n");
  printf("                              user; asks before clearing tagged ones)\n");
  printf("  --suspend [user]            Pause tasks and lock account\n");
  printf("  --resume [user]             Resume tasks and unlock account\n");
  printf("  --lock-lt                   Lock server (%d sec; root no timeout)\n", DEFAULT_USER_LOCK_TIME);
  printf("  --unlock-lt                 Release server lock\n");
  printf("  --wtime [time]              Wall time limit (30s, 3.4m, 1.5H, 2d)\n");
  printf("  --find-by-pid [pid]         Find job that owns a PID\n");
  printf("  --on-finish [tmpl]          Run command after job finishes\n");
  printf("                              Placeholders: {jobid} {output} {exitcode} {pid}\n");
  printf("                              {label} {command} {realtime} {slots}\n");
  printf("  --at [time]                 Schedule: +5m, 14:00, 2025-06-01T14:00\n");
  printf("  --no-bind                   Disable CPU binding\n");
  printf("  --no-bind-defrag            Disable CPU defrag (server start)\n");
  printf("  --n-retry [N]               Max retries if job fails within 15 sec\n");
  printf("  --add-wtime [time]          Add/subtract job wall time (root only, negative OK)\n");
  printf("  --jobid, -J [id]            Specify job ID for command\n");
  printf("  --wait-time [sec]           Wait up to this long for a submitted/\n");
  printf("                              -J job, then show its -i details\n");
  printf("  --daemon                    Run as daemon (root only)\n");
  printf("  --start-service             Start server as system service (root only)\n");
  printf("  --only-daemon               Run as sole daemon, kill competing root instances (root only)\n");

  printf("\nActions:\n");
  printf("  -A              List all users' jobs\n");
  printf("  -X              Reload user config (root only, max %d users)\n", USER_MAX);
  printf("  -K              Stop server (root only)\n");
  printf("  -C              Clear finished jobs\n");
  printf("  -l              Show job list (default; id# = work-tree tagged)\n");
#ifdef LT_GPU
  printf("  --gpu-detail    Show per-GPU memory status in the job list\n");
#endif
  printf("  -S [num]        Get/set max slots (root only)\n");
  printf("  -t [id]         Tail last 10 lines\n");
  printf("  -c [id]         Show complete output\n");
  printf("  -p [id]         Show PID\n");
  printf("  -o [id]         Show output file path\n");
  printf("  -i [id]         Show job info and resource usage (CPU/RSS)\n");
  printf("  -s [id]         Show job state\n");
  printf("  -r [id]         Remove job\n");
  printf("  -w [id]         Wait for job completion\n");
  printf("  -k [id]         Send SIGTERM\n");
  printf("  -T              SIGTERM all jobs (root only)\n");
  printf("  -u [id]         Prioritize job\n");
  printf("  -U [id-id]      Swap two jobs\n");
  printf("  -h, --help      Show this help\n");
  printf("  -V              Show version\n");

  printf("\nJob options:\n");
  printf("  -B              Exit if queue full\n");
  printf("  -n              Discard output\n");
  printf("  -O [name]       Set output filename\n");
  printf("  -z              Gzip output\n");
  printf("  -e              Separate stderr into <output>.err\n");
  printf("  -f              Run in foreground\n");
  printf("  -d              Run after last queued job\n");
  printf("  -D [ids]        Run after specified job IDs complete\n");
  printf("  -W [ids]        Run after successful (exit 0) job IDs\n");
  printf("  -L [label]      Assign a label\n");
  printf("  -N [num]        Request slots (default 1, minimum 1)\n");
#ifdef LT_GPU
  printf("  -g, --gpu [spec] Request GPU memory, e.g. \"8G,12G\" (auto),\n");
  printf("                   \"0=8G,1=12G\" or \"0=8G\" (specific GPU IDs)\n");
#endif
}

static void print_version() { puts(version); }

static void set_getopt_env() {
  old_getopt_env = getenv("POSIXLY_CORRECT");
  putenv(getopt_env);
}

static void unset_getopt_env() {
  if (old_getopt_env == NULL) {
    /* Wipe the string from the environment */
    putenv("POSIXLY_CORRECT");
  } else {
    snprintf(getopt_env, 20, "POSIXLY_CORRECT=%s", old_getopt_env);
  }
}

static void get_terminal_width() {
  struct winsize ws;
  memset(&ws, 0, sizeof(ws));
  /* ioctl fails on a non-TTY stdout (pipe, redirect, cron, systemd), leaving
   * ws uninitialised. Never trust that: fall back to a sane default width. */
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
    term_width = ws.ws_col;
  else
    term_width = 80;
}

/* 定位服务端二进制：LT_SERVER_BIN 环境变量 > /proc/self/exe 同目录 local-taskerhub > PATH */
static const char *find_server_binary(void) {
  const char *env = getenv("LT_SERVER_BIN");
#ifdef LT_DEBUG_BUILD
  /* A debug client must launch the debug server, never a production one. */
  const char *hub_name = "local-taskerhub-debug";
#else
  const char *hub_name = "local-taskerhub";
#endif
  if (env != NULL && env[0] != '\0')
    return env;
  static char path[512];
  ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 32);
  if (len > 0) {
    path[len] = '\0';
    char *slash = strrchr(path, '/');
    if (slash != NULL) {
      strcpy(slash + 1, hub_name);
      if (access(path, X_OK) == 0)
        return path;
    }
  }
  return hub_name; /* 交给 execvp 走 PATH */
}

/* --daemon/--only-daemon 直通：客户端进程原地 exec 成服务端，
 * 与拆分前"客户端进程原地变服务端"语义一致 */
static void exec_server_binary(void) {
  char *argv[6];
  int i = 0;
  argv[i++] = (char *)find_server_binary();
  argv[i++] = command_line.only_daemon ? (char *)"--only-daemon" : (char *)"--daemon";
  if (command_line.no_cpu_binding)
    argv[i++] = (char *)"--no-bind";
  if (command_line.no_bind_defrag)
    argv[i++] = (char *)"--no-bind-defrag";
  argv[i] = NULL;
  execvp(argv[0], argv);
  error("Error: cannot start the local-taskerhub server binary ('%s'). "
        "Set LT_SERVER_BIN or install 'local-taskerhub' next to 'local-tasker'.", argv[0]);
}

/* 连不上就（仅 root 且 --start-service 时）fork+exec 拉起 local-taskerhub，轮询等待。
 * 替代原 ensure_server_up(0) 的 fork-自身逻辑。 */
static void client_ensure_connected(void) {
  server_socket = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_socket == -1)
    error("getting the server socket");
  create_socket_path(&socket_path);
  if (try_connect(server_socket) == 0) {
    free(socket_path);
    socket_path = NULL;
    return;
  }
  if (!(errno == ENOENT || errno == ECONNREFUSED))
    error("Error: cannot connect to the server");
  /* Do NOT unlink a refused socket here. A server may have replaced the stale
   * socket between our failed connect() and this point, and unlinking it would
   * make the newly started server unreachable (clients loop with ENOENT).
   * Stale-socket removal belongs to the server startup path, which is the side
   * that actually binds the path. */
  int may_start;
#ifdef LT_DEBUG_BUILD
  /* Debug builds are the non-root test channel: no cgroups, no root, so the
   * client may auto-launch the server as an ordinary user and without
   * --start-service. Testing convenience beats the production guard here. */
  may_start = 1;
#else
  if (getuid() != root_UID) {
    printf("Running the LocalTasker server as the ROOT user is the only "
           "allowed option.\n");
    may_start = 0;
  } else if (!command_line.start_service) {
    error("Server not running. Start it with 'local-tasker --start-service'.");
    may_start = 0;
  } else {
    may_start = 1;
  }
#endif
  if (may_start) {
    printf("start local-tasker server\n");
    pid_t pid = fork();
    if (pid == 0) {
      setsid();
      close(0);
      close(1);
      close(2);
      char *argv[6];
      int i = 0;
      argv[i++] = (char *)find_server_binary();
      argv[i++] = (char *)"--daemon";
      if (command_line.no_cpu_binding)
        argv[i++] = (char *)"--no-bind";
      if (command_line.no_bind_defrag)
        argv[i++] = (char *)"--no-bind-defrag";
      argv[i] = NULL;
      execvp(argv[0], argv);
      _exit(127);
    }
    if (pid == -1)
      error("fork failed");
    int t;
    for (t = 0; t < 100; t++) {
      if (try_connect(server_socket) == 0)
        break;
      usleep(100 * 1000);
    }
  }
  if (try_connect(server_socket) != 0)
    error("Error: Failed to start the server.\n"
          "Hint: install 'local-taskerhub' next to 'local-tasker' or set LT_SERVER_BIN.");
}

/* Open a fresh connection to the already-running server, without touching
 * any version exchange state. Used by --wait-time for a newly submitted job:
 * the job's original connection stays with the detached driver process that
 * executes the command, while the submitting client waits on this one. */
static int open_client_connection(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd == -1)
    error("getting the server socket");
  create_socket_path(&socket_path);
  if (socket_path == NULL) {
    close(fd);
    error("cannot create the server socket path");
  }
  if (try_connect(fd) != 0) {
    free(socket_path);
    socket_path = NULL;
    close(fd);
    error("Error: cannot connect to the server");
  }
  free(socket_path);
  socket_path = NULL;
  return fd;
}

/* Keep the job connection alive in a detached process that runs the normal
 * client job driver (RUNJOB/execute/ENDJOB), while this process becomes the
 * --wait-time waiter. */
static void spawn_job_driver(void) {
  pid_t pid;
  fflush(stdout);
  fflush(stderr);
  pid = fork();
  if (pid == -1)
    error("fork failed");
  if (pid == 0) {
    go_background(); /* intermediate exits; grandchild detaches stdio */
    int rc = c_wait_server_commands();
    _exit(rc);
  }
  waitpid(pid, NULL, 0);
}

// TODO add the benchmark for the performance.
int main(int argc, char **argv) {
  int errorlevel = 0;
  client_uid = getuid();
  // printf("client_uid = %u\n", client_uid);
  init_version();
  get_terminal_width();
  process_type = CLIENT;

  set_getopt_env();
  /* This is needed in a gnu system, so getopt works well */
  default_command_line();
  parse_opts(argc, argv);
  unset_getopt_env();

  /* This will be inherited by the server, if it's run */
  ignore_sigpipe();

  if (command_line.request == c_CHECK_DAEMON) {
    c_check_daemon();
  }

  if (command_line.request == c_DAEMON || command_line.request == c_ONLY_DAEMON)
    exec_server_binary();            /* exec 成 local-taskerhub，不再返回 */
  if (command_line.need_server) {
    client_ensure_connected();
    c_check_version();
  }

  switch (command_line.request) {
  /* Reserved slots from the removed logdir commands; never dispatched. */
  case c_RESERVED_LOGDIR_GET:
  case c_RESERVED_LOGDIR_SET:
    break;
  case c_REFRESH_USER:
    if (client_uid == 0) {
      c_refresh_user();
      c_wait_server_lines();
    } else {
      printf("Only the root can refresh the local-tasker user configurations\n");
    }
    break;
  case c_DAEMON:
    break;
  case c_ONLY_DAEMON:
    break;
  case c_CHECK_DAEMON:
    break;
  case c_HOLD_JOB:
    c_hold_job(command_line.jobid);
    // c_wait_server_lines();
    break;

  case c_CONT_JOB:
    c_cont_job(command_line.jobid);
    break;
  case c_LOCK_SERVER:
    errorlevel = c_lock_server();
    break;
  case c_UNLOCK_SERVER:
    errorlevel = c_unlock_server();
    break;
  case c_SUSPEND_USER: {
    int stop_uid = client_uid;
    if (command_line.label != NULL) {
      if (client_uid == 0) {
        struct passwd *pwd = getpwnam(command_line.label);
        if (pwd == NULL) {
          printf("Error: Cannot find user: %s to stop\n", command_line.label);
          return -1;
        }
        stop_uid = pwd->pw_uid;
      } else {
        printf("Error: Cannot stop the user %s\n", command_line.label);
        return -1;
      }
    }
    if (stop_uid != 0) {
      printf("To stop user ID: %d\n", stop_uid);
    } else {
      printf("To stop all users by `Root`\n");
    }
    c_suspend_user(stop_uid);
    c_wait_server_lines();
  } break;
  case c_RESUME_USER: {
    int cont_uid = client_uid;
    if (command_line.label != NULL) {
      if (client_uid == 0) {
        struct passwd *pwd = getpwnam(command_line.label);
        if (pwd == NULL) {
          printf("Error: Cannot find user: %s to resume\n", command_line.label);
          return -1;
        }
        cont_uid = pwd->pw_uid;
      } else {
        printf("Error: Cannot resume the user %s\n", command_line.label);
        return -1;
      }
    }
    if (cont_uid != 0) {
      printf("To resume user ID: %d\n", cont_uid);
    } else {
      printf("To resume all users from `Root`\n");
    }
    c_resume_user(cont_uid);
    c_wait_server_lines();
  } break;
  case c_SHOW_VERSION:
    print_version();
    break;
  case c_SHOW_HELP:
    print_help(argv[0]);
    break;
  case c_QUEUE:
    if (command_line.command.num <= 0)
      error("Tried to queue a void command. parameters: %i",
            command_line.command.num);
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    if (command_line.schedule_time > get_monotonic_sec()) {
        time_t wall = command_line.schedule_time + (time(NULL) - get_monotonic_sec());
        struct tm *tm = localtime(&wall);
        char buf[64];
        strftime(buf, sizeof(buf), "%c", tm);
        printf("scheduled in %s after, at %s\n",
               format_schedule_delta(command_line.schedule_time), buf);
        fflush(stdout);
    }
    c_new_job();
    command_line.jobid = c_wait_newjob_ok();
    if (command_line.store_output) {
      printf("New JobID: %i\n", command_line.jobid);
      fflush(stdout);
    }
    if (command_line.has_wait_time) {
      spawn_job_driver();
      close(server_socket);
      server_socket = open_client_connection();
      errorlevel = c_wait_time_show_info(command_line.jobid,
                                         command_line.wait_time);
    } else if (command_line.should_go_background) {
      go_background();
      c_wait_server_commands();
    } else {
      errorlevel = c_wait_server_commands();
    }
    break;
  case c_LIST_ALL:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_list_jobs_all();
    c_wait_server_lines();
    break;
  case c_LIST:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_list_jobs();
    c_wait_server_lines();
    break;
  case c_KILL_SERVER:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_shutdown_server();
    break;
  case c_CLEAR_FINISHED:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_clear_finished();
    break;
  case c_CLEAR_FINISHED_JOBS:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_clear_finished_jobs();
    break;
  case c_TAIL:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    errorlevel = c_tail();
    /* This will not return! */
    break;
  case c_CAT:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    errorlevel = c_cat();
    /* This will not return! */
    break;
  case c_SHOW_OUTPUT_FILE:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_show_output_file();
    break;
  case c_SHOW_PID:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_show_pid();
    break;
  case c_KILL_ALL:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_kill_all_jobs();
    break;
  case c_KILL_JOB:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_kill_job();
    break;
  case c_INFO:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_show_info();
    break;
  case c_WAIT_TIME:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    errorlevel = c_wait_time_show_info(command_line.jobid,
                                       command_line.wait_time);
    break;
  case c_LAST_ID:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_show_last_id();
    break;
  case c_GET_LABEL:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_show_label();
    break;
  case c_ADD_WTIME:
    c_add_wtime();
    break;
  case c_REQUEUE_JOB:
    errorlevel = c_requeue_job(command_line.jobid);
    break;
  case c_SHOW_CMD:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    errorlevel = c_show_cmd();
    break;
  case c_REMOVEJOB:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_remove_job();
    break;
  case c_WAITJOB:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    errorlevel = c_wait_job();
    break;
  case c_URGENT:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_move_urgent();
    break;
  case c_SET_MAX_SLOTS:
    if (client_uid != 0) {
      printf("Reset max slots is only supported by root user!\n");
      break;
    } else {
      c_send_max_slots(command_line.max_slots);
      c_wait_server_lines();
    }
    break;
  case c_GET_MAX_SLOTS:
    c_get_max_slots();
    break;
  case c_SWAP_JOBS:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_swap_jobs();
    break;
  case c_COUNT_RUNNING:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_get_count_running();
    break;
  case c_GET_STATE:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    /* This will also print the state into stdout */
    c_get_state();
    break;
  case c_GET_ENV:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    errorlevel = c_get_env();
    break;
  case c_SET_ENV:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_set_env();
    break;
  case c_UNSET_ENV:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_unset_env();
    break;
  case c_FIND_PID:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    printf("%i\n", c_find_pid(command_line.taskpid, 1 /* deep search */));
    break;
  case c_SHOW_CREDENTIAL:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_show_credential();
    c_wait_server_lines();
    break;
  case c_UNLOCK_TAG:
    if (!command_line.need_server)
      error("The command %i needs the server", command_line.request);
    c_unlock_job_tag(command_line.jobid);
    c_wait_server_lines();
    break;
  }

  if (command_line.need_server) {
    close(server_socket);
  }
  free(command_line.depend_on);

  return errorlevel;
}
