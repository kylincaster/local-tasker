/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "defaults.h"
#include "main.h"
#include "version.h"
#include "signals.h"
#include "server_start.h"
#include "error.h"
#include "config.h"

static char version[1024];

static void init_version() {
  char *lt_version = LT_MAKE_STR(LT_VERSION);
  sprintf(version,
          "LocalTasker %s - a multi-user job scheduler like slurm.\n"
          "Build: cgroups " LT_MAKE_STR(LT_CG_VARIANT)
          ", cpu-bind " LT_MAKE_STR(LT_BIND_VARIANT) ", " LT_BUILD_KIND "\n"
          "Copyright (C) 2007-%d  Kylin JIANG - Duc Nguyen - Lluis Batlle i "
          "Rossell\n",
          lt_version, 2026);
}

static void print_version() { puts(version); }

static void print_help(const char *cmd) {
  puts(version);
  printf("\nusage: %s [--daemon | --only-daemon] [--start-service]\n"
         "       [--no-bind] [--no-bind-defrag]\n\n",
         cmd);
  printf("local-taskerhub is the local-tasker server daemon. It is normally started for "
         "you:\nrun your jobs with the client \"local-tasker\" instead of calling local-taskerhub "
         "directly.\n\n");
  printf("Options:\n");
  printf("  --config PATH   Use PATH instead of <exe dir>/config.ini\n");
  printf("  --daemon        Start the server as a daemon and return\n");
  printf("  --only-daemon   Start as sole daemon, killing competing root "
         "instances\n");
  printf("  --start-service Start the server as a system service\n");
  printf("  --no-bind       Disable CPU binding\n");
  printf("  --no-bind-defrag Disable CPU defrag\n");
  printf("  -V              Show version\n");
  printf("  -h, --help      Show this help\n");
}

static struct option longOptions[] = {{"daemon", no_argument, NULL, 0},
                                      {"only-daemon", no_argument, NULL, 0},
                                      {"start-service", no_argument, NULL, 0},
                                      {"no-bind", no_argument, NULL, 0},
                                      {"no-bind-defrag", no_argument, NULL, 0},
                                      {"config", required_argument, NULL, 'C'},
                                      {"help", no_argument, NULL, 'h'},
                                      {NULL, 0, NULL, 0}};

static void parse_server_opts(int argc, char **argv) {
  int c;
  int optionIdx = 0;

  while (1) {
    c = getopt_long(argc, argv, ":VhC:", longOptions, &optionIdx);

    if (c == -1)
      break;

    switch (c) {
    case 0:
      if (strcmp(longOptions[optionIdx].name, "daemon") == 0) {
        /* accepted, no state: starting the daemon is the default action */
      } else if (strcmp(longOptions[optionIdx].name, "only-daemon") == 0) {
        command_line.only_daemon = 1;
      } else if (strcmp(longOptions[optionIdx].name, "start-service") == 0) {
        command_line.start_service = 1;
      } else if (strcmp(longOptions[optionIdx].name, "no-bind") == 0) {
        command_line.no_cpu_binding = 1;
      } else if (strcmp(longOptions[optionIdx].name, "no-bind-defrag") == 0) {
        command_line.no_bind_defrag = 1;
      } else {
        error("Error: invalid option %s", longOptions[optionIdx].name);
      }
      break;
    case 'C':
      command_line.config_path = optarg;
      break;
    case 'V':
      print_version();
      exit(0);
    case 'h':
      print_help(argv[0]);
      exit(0);
    case ':':
      error("Error: Option -%c requires an argument.\n", optopt);
      break;
    case '?':
    default:
      error("Error: Unknown option -%c. Try %s --help.\n", optopt, argv[0]);
    }
  }

  if (optind < argc) {
    error("Error: unexpected argument '%s' (the server takes options only).\n",
          argv[optind]);
  }
}

int main(int argc, char **argv) {
  init_version();
  process_type = SERVER; /* early: startup errors also go to $LT_SOCKET.error */
  default_command_line();
  parse_server_opts(argc, argv);
  /* Configuration must be loaded and validated before anything reads a limit
   * or builds the user table. Any problem here aborts with a clear message. */
  config_load(command_line.config_path);
  /* R1: the server can no longer inherit SIGPIPE being ignored from a client
   * fork, so it has to ignore it itself. */
  ignore_sigpipe();
  ensure_server_up();
  /* Only reached when a server was already running (try_connect succeeded);
   * server_daemon() does not return. */
  printf("local-tasker server is already running.\n");
  return 0;
}
