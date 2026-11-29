/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.
*/
#ifndef ENV_H
#define ENV_H

char *get_environment(void);
/* Apply "NAME=VALUE\n" lines shipped in RUNJOB (--setenv variables). */
void apply_server_env(const char *env);

#endif /* ENV_H */
