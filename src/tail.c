/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <sys/select.h>
#include <stdlib.h>

#include <sys/time.h> /* Dep de main.h */

#include <sys/wait.h>

#include "main.h"
#include "tail.h"
#include "error.h"
#include "client.h"

enum {
    BSIZE = 1024
};

/* `-z` jobs store a gzip stream in the output file, so `-c` used to dump raw
 * compressed bytes. Detect the gzip magic and, for regular files only,
 * delegate to the external `gzip -dc` (no zlib dependency). Returns 1 when the
 * file was handled as gzip. */
static int file_is_gzip(const char *fname) {
    int fd;
    unsigned char magic[2];
    ssize_t res;
    struct stat st;

    if (stat(fname, &st) != 0 || !S_ISREG(st.st_mode))
        return 0;

    fd = open(fname, O_RDONLY);
    if (fd == -1)
        return 0;
    res = read(fd, magic, sizeof(magic));
    close(fd);

    return res == (ssize_t)sizeof(magic) && magic[0] == 0x1f && magic[1] == 0x8b;
}

/* Returns 0 on success, 1 if the caller should fall back to the raw file
 * (-1 on an error that was already reported and must not dump raw bytes). */
static int cat_gzip(const char *fname) {
    pid_t pid;
    int status = 0;

    fflush(stdout);
    pid = fork();
    if (pid == -1) {
        fprintf(stderr, "Warning: cannot fork gzip for %s; showing the raw file\n", fname);
        return 1;
    }
    if (pid == 0) {
        /* Child: gzip -dc writes to our stdout */
        execlp("gzip", "gzip", "-dc", fname, (char *)NULL);
        _exit(127);
    }

    while (waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR) {
            fprintf(stderr, "Warning: waitpid failed for gzip on %s\n", fname);
            return -1;
        }
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        /* exec failed: nothing was written, so the raw dump is safe. */
        fprintf(stderr, "Warning: gzip not found; showing the raw file %s\n", fname);
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        /* Partial output may already be on stdout: do not append raw bytes. */
        fprintf(stderr, "Warning: gzip -dc failed on %s (status %d)\n", fname, status);
        return -1;
    }
    return 0;
}

static int min(int a, int b) {
    if (a < b)
        return a;
    return b;
}

static int max(int a, int b) {
    if (a > b)
        return a;
    return b;
}

static void tail_error(const char *str) {
    error("%s .errno %i (%s)\n", str, errno, strerror(errno));
}

static void seek_at_last_lines(int fd, int lines) {
    char buf[BSIZE];
    int lines_found = 0;
    int last_lseek = BSIZE;
    int last_read = 0; /* Only to catch not doing any loop */
    int move_offset;
    int i = -1; /* Only to catch not doing any loop */

    last_lseek = lseek(fd, 0, SEEK_END);

    do {
        int next_read;
        next_read = min(last_lseek, BSIZE);

        /* we should end looping if last_lseek == 0
         * This means we already read all the file. */
        if (next_read <= 0)
            break;

        /* last_lseek will be -1 at the beginning of the file,
         * if we wanted to go farer than it. */
        last_lseek = lseek(fd, -next_read, SEEK_CUR);

        if (last_lseek == -1)
            last_lseek = lseek(fd, 0, SEEK_SET);

        last_read = read(fd, buf, next_read);
        if (last_read == -1) {
            if (errno == EINTR)
                continue;
            tail_error("Error reading");
        }


        for (i = last_read - 1; i >= 0; --i) {
            if (buf[i] == '\n') {
                ++lines_found;
                if (lines_found > lines)
                    /* We will use 'i' to calculate where to
                     * put the file cursor, before return. */
                    break;
            }
        }

        /* Go back the read bytes */
        last_lseek = lseek(fd, -last_read, SEEK_CUR);
    } while (lines_found < lines);

    /* Calculate the position */
    move_offset = i + 1;
    lseek(fd, move_offset, SEEK_CUR);
}

static void set_non_blocking(int fd) {
    long arg;

    arg = O_RDONLY | O_NONBLOCK;
    fcntl(fd, F_SETFL, arg);
}

/* if last_lines == -1, go on from the start of the file */
int tail_file(const char *fname, int last_lines) {
    int fd;
    int res;
    int waiting_end = 1;
    int end_res = 0;
    int endfile_reached = 0;
    int could_write = 1;

    fd_set readset, errorset;

    fd = open(fname, O_RDONLY);

    if (fd == -1)
        tail_error("Error: cannot open the output file");

    /* `-z` output is a gzip stream. A plain seek/read would dump compressed
     * bytes, so hand whole-file reads (`-c`) to gzip -dc. Tailing a live gzip
     * stream is not meaningful (`-t` keeps its old behaviour on the raw
     * bytes), and a non-regular file (a pipe) must keep the follow logic. */
    if (last_lines < 0 && file_is_gzip(fname)) {
        int gz;
        close(fd);
        gz = cat_gzip(fname);
        if (gz > 0) {
            /* gzip never ran: fall back to the raw bytes. */
            fd = open(fname, O_RDONLY);
        } else if (gz < 0) {
            /* gzip ran but failed (most likely a still-growing stream of a
             * running `-z` job). Partial plain text may already be on stdout,
             * so do not append the compressed remainder. */
            free((char *)fname);
            return 1;
        } else {
            free((char *)fname);
            return 0;
        }
        if (fd == -1)
            tail_error("Error: cannot open the output file");
    } else if (last_lines >= 0 && file_is_gzip(fname)) {
        /* Tailing a compressed stream would print binary garbage. Keep the
         * old raw behaviour (never crash) but say what is going on. */
        fprintf(stderr, "Warning: the job output is gzip-compressed (-z); "
                        "showing the raw file. Use -c for the decompressed text.\n");
    }

    if (last_lines >= 0)
        seek_at_last_lines(fd, last_lines);

    /* we don't want the next read calls to block. */
    set_non_blocking(fd);

    do {
        char buf[BSIZE];
        int maxfd;

        FD_ZERO(&readset);
        maxfd = -1;
        if (!endfile_reached) {
            FD_SET(fd, &readset);
            maxfd = fd;
        }
        if (waiting_end) {
            FD_SET(server_socket, &readset);
            maxfd = max(maxfd, server_socket);
        }

        FD_ZERO(&errorset);
        FD_SET(1, &errorset);
        maxfd = max(maxfd, server_socket);

        /* If we don't have fd's to wait for, let's sleep */
        if (maxfd == -1) {
            usleep(1 /* sec */* 1000000);
        } else {
            /* Otherwise, do a normal select */
            struct timeval tv = {1 /*sec*/, 0};
            res = select(maxfd + 1, &readset, 0, &errorset, &tv);
        }

        if (FD_ISSET(server_socket, &readset)) {
            end_res = c_wait_job_recv();
            waiting_end = 0;
        }

        /* We always read when select awakes */
        res = read(fd, buf, BSIZE);
        if (res == -1) {
            if (errno == EINTR || errno == EAGAIN) {
                res = 1; /* Hack for the while condition */
                continue;
            }
            tail_error("Error reading");
        }

        if (res == 0)
            endfile_reached = 1;
        else
            endfile_reached = 0;

        if (!FD_ISSET(1, &errorset)) {
            while (res > 0) {
                int wres;
                wres = write(1, buf, res);
                /* Maybe the listener doesn't want to receive more */
                if (wres < 0) {
                    could_write = 0;
                    break;
                }
                res -= wres;
            }
        } else {
            could_write = 0;
            break;
        }
    } while ((!endfile_reached || waiting_end) && could_write);

    close(fd);
    free((char*) fname);
    return end_res;
}
