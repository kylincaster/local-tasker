/*
    LocalTasker - a multi-user job scheduler like slurm.
    Copyright (C) 2007-2026  Kylin JIANG - Lluís Batlle i Rossell

    Please find the license in the provided COPYING file.

    Work-tree tag isolation: tag/credential validation, the server-side
    permission check and the list visibility filter. See worktree.h.
*/
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "worktree.h"
#include "jobs.h"
#include "user.h"

int work_tree_tag_is_set(const char *tag) {
  return tag != NULL && tag[0] != '\0';
}

int work_tree_tag_valid(const char *tag) {
  size_t len;
  const unsigned char *p;

  if (tag == NULL)
    return 1; /* no tag */
  len = strlen(tag);
  if (len >= LT_WORK_TREE_MAX)
    return 0;
  if (len == 0)
    return 1; /* explicit "no tag" */
  for (p = (const unsigned char *)tag; *p != '\0'; p++) {
    if (*p < 0x20 || *p == 0x7f || isspace(*p))
      return 0;
  }
  return 1;
}

int work_tree_credential_valid(const char *credential) {
  size_t len;
  const unsigned char *p;

  if (credential == NULL || credential[0] == '\0')
    return 0;
  len = strlen(credential);
  if (len >= LT_CREDENTIAL_MAX)
    return 0;
  for (p = (const unsigned char *)credential; *p != '\0'; p++) {
    if (*p < 0x20 || *p == 0x7f)
      return 0;
  }
  return 1;
}

void work_tree_default_credential(uid_t uid, const char *name, char *out,
                                  size_t outsz) {
  if (out == NULL || outsz == 0)
    return;
  /* Default credential: the literal "user:<name>" of the Linux account. It is
   * intentionally predictable -- the isolation guards against accidental
   * cross-instance operations, not against a hostile local user. The root
   * entry is displayed as "Root", but its credential follows the account name
   * "root", so root may also type it explicitly if desired. */
  if (uid == 0)
    name = "root";
  snprintf(out, outsz, "user:%s",
           name != NULL && name[0] != '\0' ? name : "unknown");
}

void work_tree_user_defaults(struct User *u) {
  if (u == NULL)
    return;
  if (u->credential[0] == '\0')
    work_tree_default_credential(u->uid, u->name, u->credential,
                                 sizeof(u->credential));
}

int work_tree_job_has_tag(const struct Job *p) {
  return p != NULL && work_tree_tag_is_set(p->work_tree);
}

int work_tree_job_allowed(const struct Job *p, const struct User *u,
                          const struct WorkTreeAuth *a, char *err,
                          size_t errsz) {
  const char *tag;

  if (p == NULL)
    return 1;

  tag = p->work_tree;
  /* Historical jobs without a tag are not restricted. */
  if (!work_tree_tag_is_set(tag))
    return 1;

  /* Root is the global administrator and bypasses the tag boundary. */
  if (u != NULL && u->uid == 0)
    return 1;

  if (a != NULL && work_tree_tag_is_set(a->tag)
      && strcmp(a->tag, tag) == 0)
    return 1;

  if (err != NULL && errsz > 0)
    snprintf(err, errsz,
             "Error: job [%d] is work-tree protected; pass the matching "
             "--work-tree tag.\n",
             p->jobid);
  return 0;
}

int work_tree_clear_allowed(const struct User *u, const struct WorkTreeAuth *a,
                            char *err, size_t errsz) {
  if (u != NULL && u->uid == 0)
    return 1;
  if (u != NULL && a != NULL && a->unlock && a->credential != NULL
      && strcmp(a->credential, u->credential) == 0)
    return 1;
  if (err != NULL && errsz > 0)
    snprintf(err, errsz,
             "Error: --unlock-tag requires this user's credential "
             "(--unlock-tag=<credential>).\n");
  return 0;
}

const char *work_tree_list_filter(const struct WorkTreeAuth *a) {
  if (a != NULL && work_tree_tag_is_set(a->tag))
    return a->tag;
  return NULL;
}

int work_tree_list_visible(const struct Job *p, const char *filter) {
  if (p == NULL)
    return 0;
  if (filter == NULL)
    return 1;
  return p->work_tree != NULL && strcmp(p->work_tree, filter) == 0;
}
