/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    config.c — INI configuration loading.

    All server-side configuration lives in config.ini, read at startup before
    job scheduling or resource limits are initialised. Environment variables are
    deliberately NOT consulted: a single, inspectable file makes the effective
    settings predictable and removes the environment-vs-file precedence trap.

    Layout:

        [global]
        LT_SLOTS = 16
        ...

        [user:root]          <- required; defines root's limits
        slots = 10
        max_wall_time = 604800

        [user:alice]         <- only listed users may connect
        slots = 8

    Rules enforced here:
      - [global] and [user:root] are mandatory; every global key must exist
      - only users listed via [user:NAME] (and root) are admitted
      - a user value never exceeds the corresponding global cap (it is clamped,
        and the clamp is reported)
      - a user key omitted from [user:X] is inherited from [user:root]
      - unknown sections/keys, malformed lines and non-positive numbers are
        hard errors: no silent fallback to arbitrary defaults
*/
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdarg.h>
#include <regex.h>

#include "config.h"
#include "defaults.h"

/* ---- module state ------------------------------------------------------ */

static struct LtGlobalConfig g;
static struct LtPidCleanConfig pc;
static struct LtGpuConfig gc;
static struct UserLimit root_limit;
static struct UserLimit *user_limits;
static int user_limit_count;
static int user_limit_cap;
static char *config_dir;          /* directory of the loaded config file */
static char config_path_used[PATH_MAX];

/* Runtime user reload parses the same file again. A malformed edited file must
 * not kill the running server: config_fatal() longjmps back to the reload and
 * the old state is restored. */
static jmp_buf reload_jmp;
static int reload_active;
static char reload_error[1024];
/* File currently being parsed, so a longjmp out of config_fatal() can close it
 * instead of leaking a descriptor on every failed refresh. */
static FILE *parse_fp;

static const char *config_fatal(const char *fmt, ...);

static void close_parse_file(void) {
  if (parse_fp != NULL) {
    fclose(parse_fp);
    parse_fp = NULL;
  }
}

/* ---- small helpers ---------------------------------------------------- */

static char *trim(char *s) {
  char *end;
  while (*s && isspace((unsigned char)*s)) s++;
  end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1])) end--;
  *end = '\0';
  return s;
}

/* Parse a strictly positive integer. Returns 0 on success. */
static int parse_pos_int(const char *s, long long *out) {
  char *end;
  long long v;

  if (s == NULL || *s == '\0') return -1;
  if (!isdigit((unsigned char)s[0])) return -1;   /* no sign, no space */
  errno = 0;
  v = strtoll(s, &end, 10);
  if (errno != 0 || *end != '\0') return -1;
  if (v <= 0) return -1;
  *out = v;
  return 0;
}

/* Parse a non-negative integer (0 allowed). Used by the optional
 * LT_RSS_INTERVAL, where 0 means "disable sampling". */
static int parse_nonneg_int(const char *s, long long *out) {
  char *end;
  long long v;

  if (s == NULL || *s == '\0') return -1;
  if (!isdigit((unsigned char)s[0])) return -1;
  errno = 0;
  v = strtoll(s, &end, 10);
  if (errno != 0 || *end != '\0') return -1;
  if (v < 0) return -1;
  *out = v;
  return 0;
}

static const char *resolve_path(const char *value) {
  static char buf[PATH_MAX];
  char joined[PATH_MAX];

  if (value == NULL || *value == '\0') return NULL;
  if (value[0] == '/' || config_dir == NULL)
    snprintf(joined, sizeof(joined), "%s", value);
  else
    snprintf(joined, sizeof(joined), "%s/%s", config_dir, value);

  /* Normalise "a/./b" and trailing slashes: the result is used for mkdir -p and
   * for syscalls, and "./" segments would otherwise terminate path walking
   * early. realpath() requires the path to exist, so normalise by hand. */
  {
    char *seg[256];
    int n = 0;
    char *p = joined;
    size_t out = 0;

    if (joined[0] == '/') buf[out++] = '/';
    while (*p && n < 256) {
      char *start;
      size_t len;
      while (*p == '/') p++;
      if (!*p) break;
      start = p;
      while (*p && *p != '/') p++;
      len = (size_t)(p - start);
      if (len == 1 && start[0] == '.') continue;
      seg[n++] = start;
      (void)len;
    }
    buf[out] = '\0';
    for (int i = 0; i < n; i++) {
      size_t len = strcspn(seg[i], "/");
      if (out > 0 && buf[out - 1] != '/') buf[out++] = '/';
      if (out + len >= sizeof(buf)) break;
      memcpy(buf + out, seg[i], len);
      out += len;
      buf[out] = '\0';
    }
    if (out == 0) snprintf(buf, sizeof(buf), "/");
  }
  return buf;
}

/* ---- user limit table ------------------------------------------------- */

static struct UserLimit *limit_for(const char *name, int create) {
  for (int i = 0; i < user_limit_count; i++)
    if (strcmp(user_limits[i].name, name) == 0)
      return &user_limits[i];

  if (!create) return NULL;
  if (user_limit_count == user_limit_cap) {
    int cap = user_limit_cap ? user_limit_cap * 2 : 8;
    struct UserLimit *n = (struct UserLimit *)realloc(
        user_limits, (size_t)cap * sizeof(*n));
    if (n == NULL) {
      config_fatal("out of memory while recording limits for user '%s'", name);
      return NULL;
    }
    user_limits = n;
    user_limit_cap = cap;
  }
  struct UserLimit *u = &user_limits[user_limit_count++];
  memset(u, 0, sizeof(*u));
  snprintf(u->name, sizeof(u->name), "%s", name);
  u->slots = -1;            /* -1 = inherit from [user:root] */
  u->max_wall_time = -1;
  return u;
}

/* ---- [global] keys ---------------------------------------------------- */

struct global_key {
  const char *name;
  int required;
};

static const struct global_key GLOBAL_KEYS[] = {
    {"LT_SLOTS", 1},
    {"LT_MAX_WALL_TIME", 1},
    {"LT_FIRST_JOBID", 1},
    {"LT_LOGFILE_PATH", 1},
    {"LT_SQLITE_PATH", 1},
    {"LT_MAXFINISHED", 1},
    {"LT_MAXCONN", 1},
    /* Optional: absent means DEFAULT_RSS_INTERVAL (5 s), 0 disables sampling. */
    {"LT_RSS_INTERVAL", 0},
    /* Required, non-empty service name shown in the job-list header. */
    {"LT_SERVICE_NAME", 1},
    {NULL, 0}};

static int is_global_key(const char *k) {
  for (int i = 0; GLOBAL_KEYS[i].name; i++)
    if (strcmp(GLOBAL_KEYS[i].name, k) == 0) return 1;
  return 0;
}

/* ---- parsing ---------------------------------------------------------- */

static int seen_global[9];
static int seen_user_root;
static int seen_pidclean_section;
static int seen_pc_select;
static int seen_pc_timeout;
static int seen_pc_group;
static int seen_pc_path;

/* Strip one pair of matching surrounding quotes (the documented example uses
 * select = "mpiexec|mpirun"). */
static char *unquote_value(char *s) {
  size_t n = strlen(s);
  if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"')
                 || (s[0] == '\'' && s[n - 1] == '\''))) {
    s[n - 1] = '\0';
    return s + 1;
  }
  return s;
}

static void add_pidclean_path(const char *value, int lineno,
                              const char *path) {
  const char *p = value;
  size_t len;

  if (p == NULL || *p == '\0') return;
  len = strlen(p);
  if (len >= CONFIG_PATH_MAX) {
    close_parse_file();
    config_fatal("%s:%d: [pidclean.mpi] path entry is too long (%zu bytes)",
                 path, lineno, len);
    return;
  }
  if (pc.path_count >= PIDCLEAN_MAX_PATHS) {
    close_parse_file();
    config_fatal("%s:%d: [pidclean.mpi] too many path entries (max %d)",
                 path, lineno, PIDCLEAN_MAX_PATHS);
    return;
  }
  snprintf(pc.paths[pc.path_count], CONFIG_PATH_MAX, "%s", p);
  pc.path_count++;
  seen_pc_path = 1;
}

static void set_pidclean_key(const char *key, char *val, int lineno,
                             const char *path) {
  long long v;

  if (strcmp(key, "select") == 0) {
    char *s = unquote_value(val);
    regex_t re;
    int rc;
    char err[256];

    if (*s == '\0') {
      close_parse_file();
      config_fatal("%s:%d: [pidclean.mpi] select must not be empty",
                   path, lineno);
      return;
    }
    rc = regcomp(&re, s, REG_EXTENDED | REG_NOSUB);
    if (rc != 0) {
      regerror(rc, &re, err, sizeof(err));
      close_parse_file();
      config_fatal("%s:%d: [pidclean.mpi] invalid select regex '%s': %s",
                   path, lineno, s, err);
      return;
    }
    regfree(&re);
    snprintf(pc.select, sizeof(pc.select), "%s", s);
    seen_pc_select = 1;
    return;
  }
  if (strcmp(key, "timeout") == 0) {
    if (parse_pos_int(val, &v) != 0 || v > INT_MAX) {
      close_parse_file();
      config_fatal("%s:%d: [pidclean.mpi] timeout must be a positive integer "
                   "in seconds (got '%s')", path, lineno, val);
      return;
    }
    pc.timeout = (int)v;
    seen_pc_timeout = 1;
    return;
  }
  if (strcmp(key, "group") == 0) {
    char *s = unquote_value(val);
    if (*s == '\0') {
      close_parse_file();
      config_fatal("%s:%d: [pidclean.mpi] group must not be empty",
                   path, lineno);
      return;
    }
    snprintf(pc.group, sizeof(pc.group), "%s", s);
    seen_pc_group = 1;
    return;
  }
  if (strcmp(key, "path") == 0) {
    /* A single `path =` key starts the whitelist; following indented lines
     * (without '=') are collected as additional entries. An empty value is
     * valid and means "disabled" unless continuation entries follow. */
    pc.path_count = 0;
    seen_pc_path = 1;
    if (*val != '\0') add_pidclean_path(val, lineno, path);
    return;
  }

  close_parse_file();
  config_fatal("%s:%d: unknown key '%s' in [pidclean.mpi]",
               path, lineno, key);
}

static void set_global(const char *key, const char *val, int lineno,
                       const char *path) {
  long long v;

  if (strcmp(key, "LT_SERVICE_NAME") == 0) {
    if (*val == '\0')
      config_fatal("%s:%d: LT_SERVICE_NAME must not be empty", path, lineno);
    if (strlen(val) >= sizeof(g.service_name))
      config_fatal("%s:%d: LT_SERVICE_NAME is too long (max %zu bytes)",
                   path, lineno, sizeof(g.service_name) - 1);
    snprintf(g.service_name, sizeof(g.service_name), "%s", val);
    seen_global[8] = 1;
    return;
  }
  if (strcmp(key, "LT_LOGFILE_PATH") == 0) {
    if (*val == '\0')
      config_fatal("%s:%d: LT_LOGFILE_PATH must not be empty", path, lineno);
    snprintf(g.logfile_path, sizeof(g.logfile_path), "%s", val);
    seen_global[3] = 1;
    return;
  }
  if (strcmp(key, "LT_SQLITE_PATH") == 0) {
    if (*val == '\0')
      config_fatal("%s:%d: LT_SQLITE_PATH must not be empty", path, lineno);
    snprintf(g.sqlite_path, sizeof(g.sqlite_path), "%s", val);
    seen_global[4] = 1;
    return;
  }
  if (strcmp(key, "LT_RSS_INTERVAL") == 0) {
    /* Optional monitoring knob; 0 disables RSS sampling. */
    if (parse_nonneg_int(val, &v) != 0)
      config_fatal("%s:%d: LT_RSS_INTERVAL must be a non-negative integer "
                   "(got '%s')", path, lineno, val);
    if (v > INT_MAX)
      config_fatal("%s:%d: LT_RSS_INTERVAL=%lld is out of range",
                   path, lineno, v);
    g.rss_interval = (int)v;
    seen_global[7] = 1;
    return;
  }

  if (parse_pos_int(val, &v) != 0)
    config_fatal("%s:%d: %s must be a positive integer (got '%s')",
                 path, lineno, key, val);

  if (strcmp(key, "LT_SLOTS") == 0) {
    if (v > MAX_SLOTS_LIMIT)
      config_fatal("%s:%d: LT_SLOTS=%lld exceeds the hard limit %d",
                   path, lineno, v, MAX_SLOTS_LIMIT);
    g.slots = (int)v; seen_global[0] = 1;
  } else if (strcmp(key, "LT_MAX_WALL_TIME") == 0) {
    g.max_wall_time = (int64_t)v; seen_global[1] = 1;
  } else if (strcmp(key, "LT_FIRST_JOBID") == 0) {
    if (v > INT_MAX)
      config_fatal("%s:%d: LT_FIRST_JOBID=%lld is out of range", path, lineno, v);
    g.first_jobid = (int)v; seen_global[2] = 1;
  } else if (strcmp(key, "LT_MAXFINISHED") == 0) {
    g.max_finished = (int)v; seen_global[5] = 1;
  } else if (strcmp(key, "LT_MAXCONN") == 0) {
    if (v > MAXCONN_LIMIT)
      config_fatal("%s:%d: LT_MAXCONN=%lld exceeds the hard limit %d",
                   path, lineno, v, MAXCONN_LIMIT);
    g.max_conn = (int)v; seen_global[6] = 1;
  } else {
    config_fatal("%s:%d: unknown key '%s' in [global]", path, lineno, key);
  }
}

/* ---- [GPU.config] keys ------------------------------------------------- */

/* Syntax of one AMOUNT token in a gpu_memory quota string: a positive integer
 * or decimal with an optional case-insensitive G/M suffix (no suffix = bytes).
 * Reject zero, sign prefixes, exponents and trailing garbage. */
static int gpu_amount_syntax_valid(const char *s, size_t len) {
  size_t i = 0;
  int int_digits = 0;
  int nonzero = 0;

  while (i < len && isdigit((unsigned char)s[i])) {
    if (s[i] != '0') nonzero = 1;
    int_digits++;
    i++;
  }
  if (int_digits == 0) return 0;
  if (i < len && s[i] == '.') {
    size_t frac_digits = 0;
    i++;
    while (i < len && isdigit((unsigned char)s[i])) {
      if (s[i] != '0') nonzero = 1;
      frac_digits++;
      i++;
    }
    if (frac_digits == 0) return 0;
  }
  if (i < len) {
    char c = s[i];
    if (c != 'G' && c != 'g' && c != 'M' && c != 'm') return 0;
    i++;
  }
  if (i != len) return 0;
  return nonzero; /* amounts must be strictly positive */
}

/* Validate a gpu_memory quota string of the form
 *   ID=AMOUNT[,ID=AMOUNT...]      e.g. "0=8G,1=12G,2=4G"
 * IDs must be unique and in 0..GPU_MAX_DEVICES-1. An empty string is accepted
 * by the caller as "unset"; syntactically this helper also treats it as valid
 * (no entries), while whitespace-only / empty entries are rejected except for
 * the completely empty string handled here explicitly. */
int config_gpu_memory_syntax_valid(const char *value) {
  const char *p;
  int seen_ids[GPU_MAX_DEVICES] = {0};

  if (value == NULL) return 0;
  if (*value == '\0') return 1;

  p = value;
  for (;;) {
    const char *comma = strchr(p, ',');
    const char *end = comma ? comma : p + strlen(p);
    const char *tok_start = p;
    const char *tok_end = end;
    const char *eq;
    const char *idp, *idend;
    const char *amp;
    size_t amp_len;
    int id = 0;

    while (tok_start < tok_end && isspace((unsigned char)*tok_start))
      tok_start++;
    while (tok_end > tok_start && isspace((unsigned char)tok_end[-1]))
      tok_end--;
    if (tok_start == tok_end) return 0; /* empty entry / trailing comma */

    eq = memchr(tok_start, '=', (size_t)(tok_end - tok_start));
    if (eq == NULL) return 0;
    if (memchr(eq + 1, '=', (size_t)(tok_end - (eq + 1))) != NULL) return 0;

    idp = tok_start;
    idend = eq;
    while (idp < idend && isspace((unsigned char)*idp)) idp++;
    while (idend > idp && isspace((unsigned char)idend[-1])) idend--;
    if (idp == idend) return 0;
    for (const char *q = idp; q < idend; q++) {
      if (!isdigit((unsigned char)*q)) return 0;
      id = id * 10 + (*q - '0');
      if (id >= GPU_MAX_DEVICES) return 0; /* guards overflow too */
    }
    if (seen_ids[id]) return 0;
    seen_ids[id] = 1;

    amp = eq + 1;
    while (amp < tok_end && isspace((unsigned char)*amp)) amp++;
    amp_len = (size_t)(tok_end - amp);
    if (amp_len == 0 || !gpu_amount_syntax_valid(amp, amp_len)) return 0;

    if (comma == NULL) break;
    p = comma + 1;
  }
  return 1;
}

static void set_gpu_key(const char *key, const char *val, int lineno,
                        const char *path) {
  char tmp[1024];
  char *s;
  long long v;

  if (strcmp(key, "GPU_ID") == 0) {
    char canon[CONFIG_GPU_ID_MAX];
    size_t clen = 0;
    const char *p;
    int seen_ids[GPU_MAX_DEVICES] = {0};

    snprintf(tmp, sizeof(tmp), "%s", val);
    s = trim(unquote_value(tmp));
    if (*s == '\0') {
      gc.gpu_id_list[0] = '\0';
      gc.has_gpu_id_list = 0;
      return;
    }

    p = s;
    for (;;) {
      const char *comma = strchr(p, ',');
      const char *end = comma ? comma : p + strlen(p);
      const char *tok_start = p;
      const char *tok_end = end;
      char tok[32];
      size_t tok_len;
      long long id;
      int n;

      while (tok_start < tok_end && isspace((unsigned char)*tok_start))
        tok_start++;
      while (tok_end > tok_start && isspace((unsigned char)tok_end[-1]))
        tok_end--;
      tok_len = (size_t)(tok_end - tok_start);
      if (tok_len == 0) {
        config_fatal("%s:%d: [GPU.config] GPU_ID has an empty entry",
                     path, lineno);
        return;
      }
      if (tok_len >= sizeof(tok)) {
        config_fatal("%s:%d: [GPU.config] GPU_ID entry is too long",
                     path, lineno);
        return;
      }
      memcpy(tok, tok_start, tok_len);
      tok[tok_len] = '\0';
      if (parse_nonneg_int(tok, &id) != 0 || id >= GPU_MAX_DEVICES) {
        config_fatal("%s:%d: [GPU.config] GPU_ID '%s' must be an integer "
                     "in 0..%d", path, lineno, tok, GPU_MAX_DEVICES - 1);
        return;
      }
      if (seen_ids[id]) {
        config_fatal("%s:%d: [GPU.config] duplicate GPU_ID %lld",
                     path, lineno, id);
        return;
      }
      seen_ids[id] = 1;

      n = snprintf(canon + clen, sizeof(canon) - clen, "%s%lld",
                   clen ? "," : "", id);
      if (n < 0 || (size_t)n >= sizeof(canon) - clen) {
        config_fatal("%s:%d: [GPU.config] GPU_ID list is too long "
                     "(max %d bytes)", path, lineno,
                     CONFIG_GPU_ID_MAX - 1);
        return;
      }
      clen += (size_t)n;

      if (comma == NULL) break;
      p = comma + 1;
    }
    snprintf(gc.gpu_id_list, sizeof(gc.gpu_id_list), "%s", canon);
    gc.has_gpu_id_list = 1;
    return;
  }

  if (strcmp(key, "GPU_MEMORY_POLICY") == 0
      || strcmp(key, "GPU_OVERUSE_POLICY") == 0) {
    snprintf(tmp, sizeof(tmp), "%s", val);
    s = trim(unquote_value(tmp));
    if (strcasecmp(s, "increase") == 0) {
      gc.policy = GPU_OVERUSE_INCREASE;
    } else if (strcasecmp(s, "kill") == 0) {
      gc.policy = GPU_OVERUSE_KILL;
    } else {
      config_fatal("%s:%d: [GPU.config] %s must be 'increase' or 'kill' "
                   "(got '%s')", path, lineno, key, s);
      return;
    }
    gc.has_policy = 1;
    return;
  }

  if (strcmp(key, "GPU_MONITOR_INTERVAL") == 0) {
    if (parse_pos_int(val, &v) != 0 || v > INT_MAX) {
      config_fatal("%s:%d: [GPU.config] GPU_MONITOR_INTERVAL must be a "
                   "positive integer in seconds (got '%s')",
                   path, lineno, val);
      return;
    }
    gc.monitor_interval = (int)v;
    return;
  }

  config_fatal("%s:%d: unknown key '%s' in [GPU.config] "
               "(expected GPU_ID, GPU_MEMORY_POLICY or GPU_MONITOR_INTERVAL)",
               path, lineno, key);
}

static void set_user_limit(const char *user, const char *key,
                           const char *val, int lineno, const char *path) {
  struct UserLimit *u = limit_for(user, 1);
  long long v;

  if (u == NULL) return;

  /* An INI key belongs to the section that precedes it. A global key in a
   * user section is a layout mistake (usually from appending at EOF), so say
   * exactly where it belongs instead of a bare "unknown key" (or, worse, a
   * confusing "must be a positive integer" for LT_LOGFILE_PATH). */
  if (is_global_key(key)) {
    config_fatal("%s:%d: '%s' belongs to [global], not [user:%s]",
                 path, lineno, key, user);
  }

  /* The credential is a string, not an integer, and is deliberately not
   * inherited from [user:root]: every configured user gets an independent one. */
  if (strcmp(key, "credential") == 0) {
    if (!work_tree_credential_valid(val))
      config_fatal("%s:%d: [user:%s] credential must be 1..%d bytes without "
                   "control characters",
                   path, lineno, user, LT_CREDENTIAL_MAX - 1);
    snprintf(u->credential, sizeof(u->credential), "%s", val);
    return;
  }

  /* gpu_memory is a string quota ("0=8G,1=12G"); empty means "unset". */
  if (strcmp(key, "gpu_memory") == 0) {
    char tmp[1024];
    char *s;

    snprintf(tmp, sizeof(tmp), "%s", val);
    s = trim(unquote_value(tmp));
    if (*s == '\0') {
      u->gpu_memory[0] = '\0';
      u->has_gpu_memory = 0;
      return;
    }
    if (strlen(s) >= sizeof(u->gpu_memory)) {
      config_fatal("%s:%d: [user:%s] gpu_memory is too long (%zu bytes, max %zu)",
                   path, lineno, user, strlen(s), sizeof(u->gpu_memory) - 1);
      return;
    }
    if (!config_gpu_memory_syntax_valid(s)) {
      config_fatal("%s:%d: [user:%s] invalid gpu_memory syntax '%s' "
                   "(expected ID=AMOUNT,... e.g. \"0=8G,1=12G\")",
                   path, lineno, user, s);
      return;
    }
    snprintf(u->gpu_memory, sizeof(u->gpu_memory), "%s", s);
    u->has_gpu_memory = 1;
    return;
  }

  if (parse_pos_int(val, &v) != 0)
    config_fatal("%s:%d: [user:%s] %s must be a positive integer (got '%s')",
                 path, lineno, user, key, val);

  if (strcmp(key, "slots") == 0) {
    u->slots = (int)v;
  } else if (strcmp(key, "max_wall_time") == 0) {
    u->max_wall_time = (int64_t)v;
  } else {
    config_fatal("%s:%d: unknown key '%s' in [user:%s]",
                 path, lineno, key, user);
  }
}

static int parse_file(const char *path) {
  FILE *fp;
  char line[1024];
  int lineno = 0;
  enum { SEC_NONE, SEC_GLOBAL, SEC_USER, SEC_PIDCLEAN, SEC_GPU } sect = SEC_NONE;
  char cur_user[USER_LIMIT_NAME_MAX] = "";
  int pidclean_path_block = 0;

  parse_fp = NULL;
  fp = fopen(path, "r");
  if (fp == NULL) return -1;
  parse_fp = fp;

  while (fgets(line, sizeof(line), fp) != NULL) {
    char *s;
    char *eq;
    char *key;
    char *val;

    lineno++;
    if (strchr(line, '\n') == NULL && !feof(fp)) {
      close_parse_file();
      config_fatal("%s:%d: line too long", path, lineno);
    }
    s = trim(line);
    if (*s == '\0' || *s == '#' || *s == ';') continue;

    if (*s == '[') {
      char *close = strchr(s, ']');
      char *name;
      if (close == NULL) {
        close_parse_file();
        config_fatal("%s:%d: section header missing ']'", path, lineno);
      }
      *close = '\0';
      name = trim(s + 1);
      if (*name == '\0') {
        close_parse_file();
        config_fatal("%s:%d: empty section name", path, lineno);
      }
      if (strcmp(name, "global") == 0) {
        sect = SEC_GLOBAL;
        cur_user[0] = '\0';
        pidclean_path_block = 0;
      } else if (strncmp(name, "user:", 5) == 0 && name[5] != '\0') {
        sect = SEC_USER;
        pidclean_path_block = 0;
        snprintf(cur_user, sizeof(cur_user), "%s", trim(name + 5));
        /* Register the section even when empty: a user may legitimately
         * inherit everything from [user:root] by declaring an empty section. */
        if (strcmp(cur_user, "root") == 0) seen_user_root = 1;
        limit_for(cur_user, 1);
      } else if (strcmp(name, "pidclean.mpi") == 0) {
        sect = SEC_PIDCLEAN;
        cur_user[0] = '\0';
        pidclean_path_block = 0;
        seen_pidclean_section = 1;
      } else if (strcmp(name, "GPU.config") == 0) {
        /* Accepted in every build (CPU-only builds ignore the values) so a
         * config file shared across build variants always loads. */
        sect = SEC_GPU;
        cur_user[0] = '\0';
        pidclean_path_block = 0;
      } else {
        close_parse_file();
        config_fatal("%s:%d: unknown section '[%s]' (expected [global], "
                     "[user:NAME], [pidclean.mpi] or [GPU.config])",
                     path, lineno, name);
      }
      continue;
    }

    /* Multi-line path whitelist: lines without '=' inside [pidclean.mpi]
     * while the path block is open are additional executable paths. */
    if (sect == SEC_PIDCLEAN && pidclean_path_block
        && strchr(s, '=') == NULL) {
      char *linecopy = s;
      add_pidclean_path(linecopy, lineno, path);
      continue;
    }

    eq = strchr(s, '=');
    if (eq == NULL) {
      close_parse_file();
      config_fatal("%s:%d: expected 'key = value', got '%s'", path, lineno, s);
    }
    *eq = '\0';
    key = trim(s);
    val = trim(eq + 1);
    /* An inline comment starts at a '#' or ';' that follows whitespace, which is
     * the usual INI convention. `LT_SLOTS = 16   # tuned by hand` therefore
     * works instead of failing as a non-integer. A '#' without preceding
     * whitespace is kept, so a path may still contain one. */
    {
      char *p;
      for (p = val; *p != '\0'; p++) {
        if ((*p == '#' || *p == ';') && p > val && isspace((unsigned char)p[-1])) {
          *p = '\0';
          val = trim(val);
          break;
        }
      }
    }
    if (*key == '\0') {
      close_parse_file();
      config_fatal("%s:%d: empty key", path, lineno);
    }

    if (sect == SEC_NONE) {
      close_parse_file();
      config_fatal("%s:%d: key '%s' appears before any section", path, lineno, key);
    } else if (sect == SEC_GLOBAL) {
      if (!is_global_key(key)) {
        close_parse_file();
        config_fatal("%s:%d: unknown key '%s' in [global]", path, lineno, key);
      }
      set_global(key, val, lineno, path);
    } else if (sect == SEC_USER) {
      if (strcmp(cur_user, "root") == 0) seen_user_root = 1;
      set_user_limit(cur_user, key, val, lineno, path);
    } else if (sect == SEC_PIDCLEAN) {
      /* Any key assignment ends a preceding path continuation block. */
      pidclean_path_block = 0;
      set_pidclean_key(key, val, lineno, path);
      if (strcmp(key, "path") == 0)
        pidclean_path_block = 1;
    } else {
      set_gpu_key(key, val, lineno, path);
    }
  }

  close_parse_file();
  return 0;
}

/* ---- validation / inheritance ----------------------------------------- */

static void finish_and_validate(const char *path) {
  int i;

  /* [pidclean.mpi] is optional, but when present every required key must be
   * there; an empty path is allowed (the cleaner is simply disabled). */
  if (seen_pidclean_section) {
    if (!seen_pc_select)
      config_fatal("%s: missing required key 'select' in [pidclean.mpi]",
                   path);
    if (!seen_pc_timeout)
      config_fatal("%s: missing required key 'timeout' in [pidclean.mpi]",
                   path);
    if (!seen_pc_group)
      config_fatal("%s: missing required key 'group' in [pidclean.mpi]",
                   path);
    if (!seen_pc_path)
      config_fatal("%s: missing required key 'path' in [pidclean.mpi]",
                   path);
  }

  /* [global] required keys */
  for (i = 0; GLOBAL_KEYS[i].name; i++) {
    if (GLOBAL_KEYS[i].required && !seen_global[i])
      config_fatal("%s: missing required key '%s' in [global]",
                   path, GLOBAL_KEYS[i].name);
  }
  if (!seen_user_root)
    config_fatal("%s: missing required section [user:root]", path);

  /* LT_LOGFILE_PATH is the per-job audit log FILE, never a directory. The old
   * "logdir" semantics accepted a directory, but write_logfile() opens the
   * value with fopen(..., "a"), so every job line was silently dropped. */
  {
    const char *logfile = config_resolve_path(g.logfile_path);
    struct stat st;
    size_t len = strlen(g.logfile_path);
    if (logfile != NULL && stat(logfile, &st) == 0 && S_ISDIR(st.st_mode))
      config_fatal("%s: LT_LOGFILE_PATH must name a file, not a directory "
                   "('%s')", path, g.logfile_path);
    if (len > 0 && g.logfile_path[len - 1] == '/')
      config_fatal("%s: LT_LOGFILE_PATH must name a file, not a directory "
                   "('%s')", path, g.logfile_path);
  }

  /* root limit must be explicitly configured: it is the inheritance template */
  {
    struct UserLimit *r = limit_for("root", 0);
    if (r == NULL || r->slots < 0)
      config_fatal("%s: [user:root] must define 'slots'", path);
    if (r->max_wall_time < 0)
      r->max_wall_time = g.max_wall_time;
    root_limit = *r;
  }

  /* global caps win over user values; inheritance fills the gaps */
  for (i = 0; i < user_limit_count; i++) {
    struct UserLimit *u = &user_limits[i];
    if (strcmp(u->name, "root") == 0) continue;
    if (u->slots < 0)
      u->slots = root_limit.slots;
    if (u->max_wall_time < 0)
      u->max_wall_time = root_limit.max_wall_time;
    if (!u->has_gpu_memory && root_limit.has_gpu_memory) {
      snprintf(u->gpu_memory, sizeof(u->gpu_memory), "%s",
               root_limit.gpu_memory);
      u->has_gpu_memory = 1;
    }

    if (u->slots > g.slots) {
      printf("config: [user:%s] slots=%d exceeds LT_SLOTS=%d, clamped\n",
             u->name, u->slots, g.slots);
      u->slots = g.slots;
    }
    if (u->max_wall_time > g.max_wall_time) {
      printf("config: [user:%s] max_wall_time=%lld exceeds "
             "LT_MAX_WALL_TIME=%lld, clamped\n",
             u->name, (long long)u->max_wall_time, (long long)g.max_wall_time);
      u->max_wall_time = g.max_wall_time;
    }
  }
  if (root_limit.slots > g.slots) {
    printf("config: [user:root] slots=%d exceeds LT_SLOTS=%d, clamped\n",
           root_limit.slots, g.slots);
    root_limit.slots = g.slots;
  }
  if (root_limit.max_wall_time > g.max_wall_time) {
    printf("config: [user:root] max_wall_time=%lld exceeds "
           "LT_MAX_WALL_TIME=%lld, clamped\n",
           (long long)root_limit.max_wall_time, (long long)g.max_wall_time);
    root_limit.max_wall_time = g.max_wall_time;
  }
}

/* ---- public API ------------------------------------------------------- */

int config_load(const char *explicit_path) {
  const char *path;
  char dirbuf[PATH_MAX];
  char *slash;

  memset(&g, 0, sizeof(g));
  memset(&pc, 0, sizeof(pc));
  memset(&gc, 0, sizeof(gc));
  g.rss_interval = DEFAULT_RSS_INTERVAL;
  gc.policy = GPU_OVERUSE_INCREASE;
  gc.monitor_interval = DEFAULT_GPU_MONITOR_INTERVAL;
  memset(seen_global, 0, sizeof(seen_global));
  seen_user_root = 0;
  seen_pidclean_section = 0;
  seen_pc_select = seen_pc_timeout = seen_pc_group = seen_pc_path = 0;

  if (explicit_path != NULL && *explicit_path != '\0') {
    path = explicit_path;
  } else {
    /* default: config.ini next to the running binary */
    ssize_t len = readlink("/proc/self/exe", dirbuf, sizeof(dirbuf) - 1);
    if (len <= 0) {
      config_fatal("cannot locate the executable to find config.ini");
      return -1;
    }
    dirbuf[len] = '\0';
    slash = strrchr(dirbuf, '/');
    if (slash != NULL) *slash = '\0';
    snprintf(config_path_used, sizeof(config_path_used),
             "%s/config.ini", dirbuf);
    path = config_path_used;
  }
  if (explicit_path != NULL && *explicit_path != '\0')
    snprintf(config_path_used, sizeof(config_path_used), "%s", path);

  /* remember the config's directory for relative paths inside it. It must be
   * absolute: server_main() chdir()s to the socket directory before any of this
   * is used, so a relative base would resolve against the wrong place. */
  snprintf(dirbuf, sizeof(dirbuf), "%s", path);
  slash = strrchr(dirbuf, '/');
  if (slash != NULL) *slash = '\0';
  else snprintf(dirbuf, sizeof(dirbuf), ".");
  {
    char abs[PATH_MAX];
    if (realpath(dirbuf, abs) != NULL)
      config_dir = strdup(abs);
    else
      config_dir = strdup(dirbuf);
  }

  if (access(path, R_OK) != 0)
    config_fatal("cannot read config file '%s': %s", path, strerror(errno));

  if (parse_file(path) != 0)
    config_fatal("cannot read config file '%s': %s", path, strerror(errno));

  finish_and_validate(path);
  return 0;
}

/* Re-read config.ini for user sections only. Global settings stay at their
 * startup values: the file is parsed with fresh user state, then the old g is
 * put back before validation so the new limits are clamped by the old caps.
 * Users may be reordered, added or edited; removing a configured user is a
 * hard error and leaves every piece of state untouched. */
int config_reload_users(char *errbuf, size_t errsz) {
  struct LtGlobalConfig saved_g = g;
  struct LtPidCleanConfig saved_pc = pc;
  struct LtGpuConfig saved_gc = gc;
  struct UserLimit saved_root = root_limit;
  struct UserLimit *saved_limits = user_limits;
  int saved_count = user_limit_count;
  int saved_cap = user_limit_cap;
  int saved_seen[9];
  int saved_seen_root = seen_user_root;
  int saved_seen_pidclean_section = seen_pidclean_section;
  int saved_seen_pc_select = seen_pc_select;
  int saved_seen_pc_timeout = seen_pc_timeout;
  int saved_seen_pc_group = seen_pc_group;
  int saved_seen_pc_path = seen_pc_path;
  int i;

  if (errbuf != NULL && errsz > 0) errbuf[0] = '\0';
  reload_error[0] = '\0';
  memcpy(saved_seen, seen_global, sizeof(saved_seen));

  /* Parse into fresh user state. config_dir / config_path_used stay as they
   * were at startup so relative paths keep resolving the same way. */
  memset(&g, 0, sizeof(g));
  memset(&pc, 0, sizeof(pc));
  memset(&gc, 0, sizeof(gc));
  g.rss_interval = DEFAULT_RSS_INTERVAL;
  gc.policy = GPU_OVERUSE_INCREASE;
  gc.monitor_interval = DEFAULT_GPU_MONITOR_INTERVAL;
  memset(seen_global, 0, sizeof(seen_global));
  seen_user_root = 0;
  seen_pidclean_section = 0;
  seen_pc_select = seen_pc_timeout = seen_pc_group = seen_pc_path = 0;
  user_limits = NULL;
  user_limit_count = 0;
  user_limit_cap = 0;

  reload_active = 1;
  if (setjmp(reload_jmp) == 0) {
    if (parse_file(config_path_used) != 0) {
      snprintf(reload_error, sizeof(reload_error),
               "cannot read config file '%s'", config_path_used);
      longjmp(reload_jmp, 1);
    }
    g = saved_g; /* global settings are fixed for the life of the server */
    pc = saved_pc;
    gc = saved_gc; /* [GPU.config] is global-like too: validated but kept */
    finish_and_validate(config_path_used);

    for (i = 0; i < saved_count; i++) {
      if (config_user_limit(saved_limits[i].name) == NULL) {
        snprintf(reload_error, sizeof(reload_error),
                 "would remove user '%s'", saved_limits[i].name);
        longjmp(reload_jmp, 1);
      }
    }
    reload_active = 0;
    free(saved_limits);
    return 0;
  }
  reload_active = 0;

  /* Failure: put back the exact state that was live before the reload. */
  g = saved_g;
  pc = saved_pc;
  gc = saved_gc;
  root_limit = saved_root;
  free(user_limits);
  user_limits = saved_limits;
  user_limit_count = saved_count;
  user_limit_cap = saved_cap;
  memcpy(seen_global, saved_seen, sizeof(seen_global));
  seen_user_root = saved_seen_root;
  seen_pidclean_section = saved_seen_pidclean_section;
  seen_pc_select = saved_seen_pc_select;
  seen_pc_timeout = saved_seen_pc_timeout;
  seen_pc_group = saved_seen_pc_group;
  seen_pc_path = saved_seen_pc_path;
  if (errbuf != NULL && errsz > 0)
    snprintf(errbuf, errsz, "%s",
             reload_error[0] ? reload_error : "config reload failed");
  return -1;
}

const struct LtGlobalConfig *config_global(void) { return &g; }
const struct LtPidCleanConfig *config_pidclean(void) { return &pc; }
const struct LtGpuConfig *config_gpu(void) { return &gc; }
const struct UserLimit *config_root_limit(void) { return &root_limit; }

const struct UserLimit *config_user_limit(const char *name) {
  struct UserLimit *u;
  if (name == NULL) return NULL;
  u = limit_for(name, 0);
  return u ? u : NULL;
}

int config_user_limit_count(void) { return user_limit_count; }

const struct UserLimit *config_user_limit_at(int i) {
  if (i < 0 || i >= user_limit_count) return NULL;
  return &user_limits[i];
}

const char *config_path(void) { return config_path_used; }

/* Resolve a path from the config relative to the config file's directory.
 * Returned pointer is valid until the next call. */
const char *config_resolve_path(const char *value) {
  return resolve_path(value);
}

void config_dump(FILE *out) {
  fprintf(out, "  Config      : %s\n", config_path_used);
  fprintf(out, "  LT_SERVICE_NAME = %s\n", g.service_name);
  fprintf(out, "  LT_SLOTS       = %d\n", g.slots);
  fprintf(out, "  LT_MAX_WALL_TIME = %lld\n", (long long)g.max_wall_time);
  fprintf(out, "  LT_FIRST_JOBID = %d\n", g.first_jobid);
  fprintf(out, "  LT_LOGFILE_PATH = %s\n", g.logfile_path);
  fprintf(out, "  LT_SQLITE_PATH  = %s\n", g.sqlite_path);
  fprintf(out, "  LT_MAXFINISHED  = %d\n", g.max_finished);
  fprintf(out, "  LT_MAXCONN      = %d\n", g.max_conn);
  fprintf(out, "  LT_RSS_INTERVAL = %d%s\n", g.rss_interval,
          g.rss_interval > 0 ? " s" : " (RSS sampling disabled)");
  fprintf(out, "  GPU_ID         = %s\n",
          gc.gpu_id_list[0] ? gc.gpu_id_list : "(all)");
  fprintf(out, "  GPU policy     = %s\n",
          gc.policy == GPU_OVERUSE_KILL ? "kill" : "increase");
  fprintf(out, "  GPU monitor    = %d s\n", gc.monitor_interval);
  if (pc.path_count > 0) {
    fprintf(out, "  PID cleaner: enabled (select=\"%s\", group=%s, timeout=%ds, "
                 "paths=%d)\n", pc.select, pc.group, pc.timeout,
            pc.path_count);
    for (int i = 0; i < pc.path_count; i++)
      fprintf(out, "    path: %s\n", pc.paths[i]);
  } else {
    fprintf(out, "  PID cleaner: disabled (no path configured)\n");
  }
  fprintf(out, "  Users (slots / max_wall_time):\n");
  fprintf(out, "    %-12s %5d / %lld%s%s\n",
          "root", root_limit.slots, (long long)root_limit.max_wall_time,
          root_limit.has_gpu_memory ? " gpu_mem=" : "",
          root_limit.has_gpu_memory ? root_limit.gpu_memory : "");
  for (int i = 0; i < user_limit_count; i++) {
    if (strcmp(user_limits[i].name, "root") == 0) continue;
    fprintf(out, "    %-12s %5d / %lld%s%s\n", user_limits[i].name,
            user_limits[i].slots, (long long)user_limits[i].max_wall_time,
            user_limits[i].has_gpu_memory ? " gpu_mem=" : "",
            user_limits[i].has_gpu_memory ? user_limits[i].gpu_memory : "");
  }
}

/* Record a hard failure before exiting: the message goes to stderr and to the
 * diagnostic log if the server has already opened it. */
static const char *config_fatal(const char *fmt, ...) {
  va_list ap;
  char msg[1024];

  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);

  if (reload_active) {
    close_parse_file();
    snprintf(reload_error, sizeof(reload_error), "%s", msg);
    longjmp(reload_jmp, 1);
  }
  fprintf(stderr, "Error: config: %s\n", msg);
  fflush(stderr);
  exit(EXIT_FAILURE);
  return NULL;
}
