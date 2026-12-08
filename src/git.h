/* git.h -- a cheap read of the repo state for the footer: branch, ahead/behind,
   and the dirty counts. Parses `git status --porcelain=v2 --branch`.
   No caching here; the caller decides when to rescan. */
#ifndef CHAT_GIT_H
#define CHAT_GIT_H

#include "util.h"

typedef struct {
  int valid;          /* 1 if the cwd is inside a work tree */
  char branch[256];   /* branch.head, or a short oid when detached */
  int detached;
  int ahead, behind;  /* vs upstream; 0 when there is no upstream */
  int staged;         /* index changes not in HEAD (.M/.A/.D/.R/.C) */
  int modified;       /* worktree changes (.M/.D/.T) */
  int untracked;      /* ? */
  int conflicted;     /* u */
} GitInfo;

/* Parse one `git status --porcelain=v2 --branch` dump. Pure: no fork, no I/O,
   so the tests drive it with fixtures. */
void git_parse(const char *porcelain, GitInfo *g);

/* Run that command for the cwd and parse it. Returns 1 when in a repo (info
   filled), 0 otherwise (no git, not a repo, or it timed out). */
int git_status(GitInfo *g);

/* Append the render for footer line 1: " on main ↑2↓1 +3 ~1 ?2" with colour.
   Appends nothing when !g->valid. */
void git_render(buf *b, const GitInfo *g);

#endif
