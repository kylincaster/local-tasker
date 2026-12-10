/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Work-tree tag isolation.

    A job may carry an opaque "work-tree" tag (--work-tree <tag>). The tag is
    a permission token, not a display label: operations on a tagged job require
    either the matching tag or a successful --unlock-tag credential. Untagged
    jobs keep the historical behaviour (no extra check).

    This module is shared by the client and the server. The server enforces
    every rule; the client only echoes the CLI options into the request.
*/
#ifndef WORKTREE_H
#define WORKTREE_H

#include <stddef.h>
#include <sys/types.h>

#define LT_WORK_TREE_MAX 128
#define LT_CREDENTIAL_MAX 128

struct Job;
struct User;

/* What the client supplied for one request. `tag` and `credential` may be
 * NULL or empty; `unlock` is 1 when --unlock-tag was used. */
struct WorkTreeAuth {
  const char *tag;
  int unlock;
  const char *credential;
};

/* A tag is 1..LT_WORK_TREE_MAX-1 bytes of printable, non-whitespace text.
 * NULL/empty means "no tag" and is valid (historical untagged job). */
int work_tree_tag_valid(const char *tag);
int work_tree_tag_is_set(const char *tag);
int work_tree_credential_valid(const char *credential);

/* Fallback credential for a Linux user: "user:<USER_NAME>". It is
 * intentionally predictable: this feature prevents accidental cross-instance
 * operations, it is not a secret-protection mechanism (the calling LLM is
 * trusted). A per-user `credential = ...` in config.ini overrides it. */
void work_tree_default_credential(uid_t uid, const char *name, char *out,
                                  size_t outsz);

/* Fill u->credential when empty (configured value wins). */
void work_tree_user_defaults(struct User *u);

/* Server-side permission check for one job operation. Returns 1 when allowed,
 * 0 when denied (err then holds a user-facing "Error: ..." line). Rules:
 *   - untagged job            -> allowed (backwards compatible)
 *   - root                    -> allowed
 *   - --work-tree == job tag  -> allowed
 *   - anything else           -> denied
 * The check never reveals the job's tag. --unlock-tag is NOT an operation
 * bypass: it is the standalone tag-removal action checked below. */
int work_tree_job_allowed(const struct Job *p, const struct User *u,
                          const struct WorkTreeAuth *a, char *err,
                          size_t errsz);

/* Server-side check for the standalone --unlock-tag action, which removes a
 * job's tag. Root is allowed; every other user must present their own
 * credential (config.ini `credential`, or the "user:<name>" default). */
int work_tree_clear_allowed(const struct User *u, const struct WorkTreeAuth *a,
                            char *err, size_t errsz);

/* Visibility filter for a list request: only an explicit --work-tree filters
 * the list. Without it the list always shows every job (tagged or not), and
 * there is deliberately no config default. NULL means "no filter". */
const char *work_tree_list_filter(const struct WorkTreeAuth *a);

/* 1 when the job must appear under `filter` (NULL shows everything). */
int work_tree_list_visible(const struct Job *p, const char *filter);

int work_tree_job_has_tag(const struct Job *p);

#endif /* WORKTREE_H */
