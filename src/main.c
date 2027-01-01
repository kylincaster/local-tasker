/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "defaults.h"
#include "main.h"
#include "version.h"
#include "signals.h"
#include "server_start.h"
#include "sockpath.h"
#include "user.h"
#include "error.h"
#include "config.h"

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
  printf("  -k, --shutdown  Ask the running server to shut down (root only)\n");
  printf("  -X, --refresh-config  Reload user sections of config.ini (root only)\n");
  printf("  --reset-slots N  Set the service-wide slot limit to N (root only;\n"
         "                   requeues running jobs if they exceed the new limit)\n");
  printf("  -V              Show version\n");
  printf("  -h, --help      Show this help\n");
}

static struct option longOptions[] = {{"daemon", no_argument, NULL, 0},
                                      {"only-daemon", no_argument, NULL, 0},
                                      {"start-service", no_argument, NULL, 0},
                                      {"no-bind", no_argument, NULL, 0},
                                      {"no-bind-defrag", no_argument, NULL, 0},
                                      {"shutdown", no_argument, NULL, 'k'},
                                      {"refresh-config", no_argument, NULL, 'X'},
                                      {"reset-slots", required_argument, NULL, 0},
                                      {"config", required_argument, NULL, 'C'},
                                      {"help", no_argument, NULL, 'h'},
                                      {NULL, 0, NULL, 0}};

static void parse_server_opts(int argc, char **argv) {
  int c;
  int optionIdx = 0;

  while (1) {
    c = getopt_long(argc, argv, ":VhC:kX", longOptions, &optionIdx);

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
      } else if (strcmp(longOptions[optionIdx].name, "reset-slots") == 0) {
        char *end = NULL;
        long long value;
        errno = 0;
        value = strtoll(optarg, &end, 10);
        if (optarg[0] == '\0' || end == NULL || *end != '\0'
            || errno == ERANGE || value < 0 || value > INT_MAX)
          error("Error: --reset-slots requires an integer N >= 0 (got '%s').\n",
                optarg);
        command_line.hub_action = HUB_RESET_SLOTS;
        command_line.reset_slots = (int)value;
      } else {
        error("Error: invalid option %s", longOptions[optionIdx].name);
      }
      break;
    case 'C':
      command_line.config_path = optarg;
      break;
    case 'k':
      command_line.hub_action = HUB_SHUTDOWN;
      break;
    case 'X':
      command_line.hub_action = HUB_REFRESH;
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

/* Talk to an already running server; never start a daemon for these actions. */
static void hub_control_action(void) {
  struct Msg m = default_msg();
  int res;
  char *line;

  server_socket = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_socket == -1)
    error("getting the server socket");
  create_socket_path(&socket_path);
  if (try_connect(server_socket) != 0)
    error("Server not running. Start it with 'local-taskerhub --daemon'.");

  if (getuid() != root_UID) {
    const char *what = "refresh config of";
    if (command_line.hub_action == HUB_SHUTDOWN)
      what = "shutdown";
    else if (command_line.hub_action == HUB_RESET_SLOTS)
      what = "reset slots of";
    printf("Only the root can %s the local-tasker server\n", what);
    close(server_socket);
    return;
  }

  if (command_line.hub_action == HUB_SHUTDOWN) {
    m.type = KILL_SERVER;
    send_msg(server_socket, &m);
    printf("Shutdown request sent.\n");
    close(server_socket);
    return;
  }

  if (command_line.hub_action == HUB_RESET_SLOTS) {
    m.type = RESET_SLOTS;
    m.u.max_slots = command_line.reset_slots;
    send_msg(server_socket, &m);
    while (1) {
      res = recv_msg(server_socket, &m);
      if (res <= 0 || res != (int)sizeof(m))
        break;
      if (m.type != LIST_LINE || m.u.size <= 0)
        break;
      line = malloc((size_t)m.u.size);
      if (line == NULL)
        break;
      if (recv_bytes(server_socket, line, m.u.size) == m.u.size)
        printf("%s", line);
      free(line);
    }
    close(server_socket);
    return;
  }

  m.type = REFRESH_USERS;
  send_msg(server_socket, &m);
  res = recv_msg(server_socket, &m);
  if (res == (int)sizeof(m) && m.type == LIST_LINE && m.u.size > 0) {
    line = malloc((size_t)m.u.size);
    if (line != NULL) {
      if (recv_bytes(server_socket, line, m.u.size) == m.u.size)
        printf("%s", line);
      free(line);
    }
  } else {
    printf("Refresh request sent.\n");
  }
  close(server_socket);
}

int main(int argc, char **argv) {
  init_version();
  process_type = SERVER; /* early: startup errors also go to $LT_SOCKET.error */
  default_command_line();
  parse_server_opts(argc, argv);
  if (command_line.hub_action != HUB_NONE) {
    hub_control_action();
    return 0;
  }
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
