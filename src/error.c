/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <unistd.h>
#include <stdio.h>
#include <time.h>
#include <sys/types.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/time.h>

#include "main.h"
#include "error.h"
#include "sockpath.h"
#include "server.h"
#include "sqlite.h"
#include "notify.h"
#include "msgdump.h"
#include "jobs.h"
#include "version.h"

#define ERROR_FILE_MAX_SIZE (32u * 1024u * 1024u)
#define ERROR_MSG_MAX_SIZE 2048

enum Etype
{
    WARNING,
    ERROR,
    DEBUG
};

/* Declared in main.h as extern */
enum ProcessType process_type;

static int real_errno;

/* Local protos */
static void dump_structs(FILE *out);


static void print_date(FILE *out)
{
    time_t t;
    const char *tstr;

    t = time(NULL);
    tstr = ctime(&t);

    fprintf(out, "date %s", tstr);
}

static void format_date_time(char *buf, size_t size)
{
    time_t t;
    struct tm *tm;

    t = time(NULL);
    tm = localtime(&t);
    if (tm == NULL || strftime(buf, size, "%Y-%m-%d %H:%M:%S", tm) == 0)
        snprintf(buf, size, "0000-00-00 00:00:00");
}

static void trim_trailing_newline(char *str)
{
    size_t len;

    len = strlen(str);
    while (len > 0 && (str[len - 1] == '\n' || str[len - 1] == '\r'))
        str[--len] = '\0';
}

static void dump_proc_info(FILE *out)
{
    print_date(out);
    fprintf(out, "pid %i\n", getpid());
    if (process_type == SERVER)
        fprintf(out, "type SERVER\n");
    else if (process_type == CLIENT)
        fprintf(out, "type CLIENT\n");
    else
        fprintf(out, "type UNKNOWN\n");
}

static void rotate_error_file(const char *path)
{
    struct stat st;
    char *rotated;
    size_t size;

    if (stat(path, &st) != 0)
        return;
    if (!S_ISREG(st.st_mode) || st.st_size <= (off_t)ERROR_FILE_MAX_SIZE)
        return;

    size = strlen(path) + 3; /* ".1" + '\0' */
    rotated = malloc(size);
    if (rotated == NULL)
        return;

    snprintf(rotated, size, "%s.1", path);
    /* rename() replaces an existing .1, keeping a single generation. */
    if (rename(path, rotated) == 0)
        chmod(rotated, 0644);
    free(rotated);
}

static FILE * open_error_file()
{
    int fd;
    FILE* out;
    char *path;
    char *new_path;
    size_t path_len;

    create_socket_path(&path);
    if (path == NULL)
        return 0;

    /* "<socket path>.error", allocated to the exact size: the previous version
     * built it with strncpy/strncat into a hand-sized buffer and did not check
     * malloc() at all. */
    path_len = strlen(path);
    new_path = malloc(path_len + sizeof(".error"));
    if (new_path == NULL) {
        free(path);
        return 0;
    }
    memcpy(new_path, path, path_len);
    memcpy(new_path + path_len, ".error", sizeof(".error"));
    free(path);

    rotate_error_file(new_path);

    fd = open(new_path, O_CREAT | O_APPEND | O_WRONLY, 0644);
    if (fd == -1) {
        free(new_path);
        return 0;
    }

    /* Force 0644 even if the file already existed with another mode. */
    if (fchmod(fd, 0644) != 0) {
        /* Best effort: keep the descriptor usable even if chmod fails. */
    }

    out = fdopen(fd, "a");
    if (out == NULL) {
        close(fd);
        free(new_path);
        return 0;
    }

    free(new_path);

    return out;
}

static void print_error(FILE *out, enum Etype type, const char *str, va_list ap) {
    fprintf(out, "-------------------");
    if (type == ERROR)
        fprintf(out, "Error\n");
    else if (type == WARNING)
        fprintf(out, "Warning\n");
    else if (type == DEBUG)
        fprintf(out, "Debug\n");
    else
        fprintf(out, "Unknown kind of error\n");

    fprintf(out, " Msg: ");

    vfprintf(out, str, ap);

    fprintf(out, "\n");
    if (type != DEBUG)
        fprintf(out, " errno %i, \"%s\"\n", real_errno, strerror(real_errno));
}

static void problem(enum Etype type, const char *str, va_list ap) {
    FILE *out;
    char msg[ERROR_MSG_MAX_SIZE];
    char date[32];

    if (process_type != SERVER)
        return;

    out = open_error_file();
    if (out == 0)
        return;

    /* out is ready */
    if (type == WARNING) {
        vsnprintf(msg, sizeof(msg), str, ap);
        trim_trailing_newline(msg);
        format_date_time(date, sizeof(date));
        fprintf(out, "%s pid=%i WARNING %s errno=%i (%s)\n",
                date, getpid(), msg, real_errno, strerror(real_errno));
    } else {
        print_error(out, type, str, ap);
        if (type == ERROR)
            dump_structs(out);
    }

    /* this will close the fd also */
    fclose(out);
}

static void problem_msg(enum Etype type, const struct Msg *m, const char *str, va_list ap) {
    FILE *out;
    char msg[ERROR_MSG_MAX_SIZE];
    char date[32];

    if (process_type != SERVER)
        return;

    out = open_error_file();
    if (out == 0)
        return;

    /* out is ready */
    if (type == WARNING) {
        vsnprintf(msg, sizeof(msg), str, ap);
        trim_trailing_newline(msg);
        format_date_time(date, sizeof(date));
        fprintf(out, "%s pid=%i WARNING msgtype=%i %s errno=%i (%s)\n",
                date, getpid(), (int)m->type, msg,
                real_errno, strerror(real_errno));
    } else {
        print_error(out, type, str, ap);
        if (type == ERROR) {
            msgdump(out, m);
            dump_structs(out);
        }
    }

    /* this will close the fd also */
    fclose(out);
}

void error_file_banner(const char *socket_path) {
    FILE *out;
    char date[32];

    out = open_error_file();
    if (out == 0)
        return;

    format_date_time(date, sizeof(date));
    fprintf(out,
            "%s ===== LocalTasker server start version=%s cgroups=%s cpu-bind=%s gpu=%s pid=%i socket=%s max_jobs=%i max_slots=%i =====\n",
            date, LT_MAKE_STR(LT_VERSION), LT_MAKE_STR(LT_CG_VARIANT),
            LT_MAKE_STR(LT_BIND_VARIANT), LT_MAKE_STR(LT_GPU_VARIANT), getpid(),
            socket_path != NULL ? socket_path : "", max_jobs, max_slots);

    /* this will close the fd also */
    fclose(out);
}

void error(const char *str, ...) {
    va_list ap;
    va_list ap_err;

    va_start(ap, str);
    va_copy(ap_err, ap);

    real_errno = errno;

    // if (process_type == CLIENT) {
    vfprintf(stderr, str, ap_err);
    fputc('\n', stderr);
    // }
    va_end(ap_err);

    problem(ERROR, str, ap);
    va_end(ap);
    close_sqlite();
    exit(EXIT_FAILURE);
}

void debug(const char *str, ...)
{
    va_list ap;
    va_list ap_err;

    va_start(ap, str);
    va_copy(ap_err, ap);

    real_errno = errno;

    //if (process_type == CLIENT)
    // {
    vfprintf(stderr, str, ap_err);
    fputc('\n', stderr);
    //}
    va_end(ap_err);

    problem(DEBUG, str, ap);
    va_end(ap);
}

void error_msg(const struct Msg *m, const char *str, ...)
{
    va_list ap;

    va_start(ap, str);

    real_errno = errno;

    problem_msg(ERROR, m, str, ap);
    va_end(ap);
    exit(EXIT_FAILURE);
}

void warning(const char *str, ...) {
    va_list ap;

    va_start(ap, str);

    real_errno = errno;

    problem(WARNING, str, ap);
    va_end(ap);
}

void warning_msg(const struct Msg *m, const char *str, ...) {
    va_list ap;

    va_start(ap, str);

    real_errno = errno;

    problem_msg(WARNING, m, str, ap);
    va_end(ap);
}

static void dump_structs(FILE *out) {
    dump_proc_info(out);
    if (process_type == SERVER) {
        dump_jobs_struct(out);
        dump_notifies_struct(out);
        dump_conns_struct(out);
    }
}
