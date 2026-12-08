/* git.c -- parse `git status --porcelain=v2 --branch` for the footer. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "git.h"
#include "tty.h"

/* One header line "# branch.head <name>", or "# branch.oid <oid>". */
static void parse_header(const char *line, size_t len, GitInfo *g) {
  const char *head = "# branch.head ";
  const char *oid = "# branch.oid ";
  const char *ab = "# branch.ab ";
  size_t hl = strlen(head), ol = strlen(oid), al = strlen(ab);
  if (len >= hl && !strncmp(line, head, hl)) {
    g->valid = 1; /* a branch.head line only appears inside a work tree */
    size_t n = len - hl;
    while (n && (line[hl + n - 1] == '\n' || line[hl + n - 1] == '\r')) n--;
    /* "(detached)" means the oid line carries the real value */
    if (n == 10 && !strncmp(line + hl, "(detached)", 10)) {
      g->detached = 1;
      return;
    }
    if (n >= sizeof g->branch) n = sizeof g->branch - 1;
    memcpy(g->branch, line + hl, n);
    g->branch[n] = 0;
  } else if (len >= al && !strncmp(line, ab, al)) {
    /* "# branch.ab +2 -1": ahead and behind the upstream */
    int a = 0, bh = 0;
    if (sscanf(line + al, "+%d -%d", &a, &bh) == 2) {
      g->ahead = a;
      g->behind = bh;
    }
  } else if (len >= ol && !strncmp(line, oid, ol)) {
    size_t n = len - ol;
    while (n && (line[ol + n - 1] == '\n' || line[ol + n - 1] == '\r')) n--;
    /* Always record the short HEAD commit: it pins the footer to the exact
       revision even on a branch. "(initial)" means an unborn HEAD (no commit):
       leave oid empty and let branch render alone. */
    if (n >= 7 && strncmp(line + ol, "(initial)", 9)) {
      memcpy(g->oid, line + ol, 7);
      g->oid[7] = 0;
      /* detached: the oid *is* the head label, so it fills the branch slot */
      if (g->detached || !g->branch[0]) {
        memcpy(g->branch, line + ol, 7);
        g->branch[7] = 0;
      }
    }
  }
}

void git_parse(const char *p, GitInfo *g) {
  memset(g, 0, sizeof *g);
  if (!p) return;
  const char *s = p;
  while (*s) {
    const char *nl = strchr(s, '\n');
    size_t len = nl ? (size_t)(nl - s) : strlen(s);
    if (len == 0) {
      s = nl ? nl + 1 : s + len;
      continue;
    }
    if (s[0] == '#') {
      parse_header(s, len, g);
    } else if (s[0] == '1' || s[0] == '2') {
      /* "1 XY ..." / "2 XY ...": XY is the index/worktree status pair */
      g->valid = 1;
      if (len >= 4) {
        if (s[2] != '.') g->staged++;
        if (s[3] != '.') g->modified++;
      }
    } else if (s[0] == 'u') {
      g->valid = 1;
      g->conflicted++;
    } else if (s[0] == '?') {
      g->valid = 1;
      g->untracked++;
    } else if (s[0] == '!') {
      g->valid = 1; /* ignored: not a change, but it does mean a real repo */
    }
    s = nl ? nl + 1 : s + len;
  }
}

int git_status(GitInfo *g) {
  int fds[2];
  if (pipe(fds) < 0) return 0;
  pid_t pid = fork();
  if (pid == 0) {
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, 0);
      dup2(devnull, 2); /* git's "not a repository" goes here, not to the UI */
      close(devnull);
    }
    dup2(fds[1], 1);
    close(fds[0]);
    close(fds[1]);
    execlp("git", "git", "status", "--porcelain=v2", "--branch",
           (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    return 0;
  }
  buf raw = {0};
  char b[8192];
  ssize_t r;
  while ((r = read(fds[0], b, sizeof b)) > 0) buf_add(&raw, b, (size_t)r);
  close(fds[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
  git_parse(raw.p, g);
  buf_free(&raw);
  return ok && g->valid;
}

void git_render(buf *b, const GitInfo *g) {
  if (!g->valid) return;
  buf_adds(b, " on ");
  buf_adds(b, C_USER);
  buf_adds(b, g->branch[0] ? g->branch : "?");
  buf_adds(b, C_RST);
  buf_adds(b, C_DIM);
  /* Pin the exact revision: the short oid after the branch. Detached already
     reads as the oid, so skip it there. A "*" flags anything uncommitted —
     staged, worktree, untracked or conflicted — the one-glance dirty bit. */
  if (!g->detached && g->oid[0]) {
    buf_addc(b, ' ');
    buf_adds(b, g->oid);
  }
  if (g->staged || g->modified || g->untracked || g->conflicted) {
    buf_adds(b, C_WARN);
    buf_addc(b, '*');
    buf_adds(b, C_DIM);
  }
  if (g->ahead) buf_addf(b, " \xe2\x86\x91%d", g->ahead);
  if (g->behind) buf_addf(b, " \xe2\x86\x93%d", g->behind);
  buf_adds(b, C_RST);
  if (g->staged) {
    buf_adds(b, C_USER);
    buf_addf(b, " +%d", g->staged);
    buf_adds(b, C_RST);
  }
  if (g->modified) {
    buf_adds(b, C_WARN); /* amber: worktree edits */
    buf_addf(b, " ~%d", g->modified);
    buf_adds(b, C_RST);
  }
  if (g->untracked) {
    buf_adds(b, C_DIM);
    buf_addf(b, " ?%d", g->untracked);
    buf_adds(b, C_RST);
  }
  if (g->conflicted) {
    buf_adds(b, C_ERR);
    buf_addf(b, " !%d", g->conflicted);
    buf_adds(b, C_RST);
  }
  buf_adds(b, C_DIM);
}
