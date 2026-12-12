/* context.c -- discover AGENTS.md files and fold them into the system prompt.
   No knowledge of the API or the conversation; it only reads files and writes
   a buffer. */
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "context.h"
#include "util.h"

#define CONTEXT_MAX_DEFAULT ((size_t)32 * 1024)
#define CONTEXT_MAX_FILES 128

size_t context_budget(void) {
  const char *s = getenv("CHAT_AGENTS_MAX");
  if (s && *s) {
    char *end;
    long v = strtol(s, &end, 10);
    if (*end == 0 && v > 0) return (size_t)v;
  }
  return CONTEXT_MAX_DEFAULT;
}

char *context_find_file(const char *dir) {
  /* Override wins: a directory that ships AGENTS.override.md means its
     AGENTS.md is not what should apply here. */
  const char *names[] = {"AGENTS.override.md", "AGENTS.md"};
  for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", dir, names[i]) >=
        (int)sizeof path)
      continue;
    if (access(path, R_OK) == 0) return xstrdup(path);
  }
  return NULL;
}

/* Append one file to `out`, with a path header, stopping at the total budget
   cap. Returns 1 when the file was opened (whatever it contributed). */
static int append_file(buf *out, const char *path, size_t cap) {
  if (out->n >= cap) return 0;
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  buf_adds(out, "\n\n### ");
  buf_adds(out, path);
  buf_addc(out, '\n');
  char tmp[8192];
  size_t n;
  while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) {
    if (out->n >= cap) break;      /* headers alone can already be over */
    if (n > cap - out->n) n = cap - out->n;
    buf_add(out, tmp, n);
  }
  fclose(f);
  return 1;
}

int context_append(buf *dst, const char *cwd, const char *home) {
  const char *dis = getenv("CHAT_NO_AGENTS");
  if (dis && *dis) return 0;
  size_t cap = context_budget();

  char base[PATH_MAX];
  if (!realpath(cwd && *cwd ? cwd : ".", base)) return 0;

  buf out = {0};
  int count = 0;

  /* Global file first: universal rules that apply wherever the agent runs. */
  if (home && *home) {
    char gdir[PATH_MAX];
    if (snprintf(gdir, sizeof gdir, "%s/.config/phlaude", home) <
        (int)sizeof gdir) {
      char *f = context_find_file(gdir);
      if (f) {
        count += append_file(&out, f, cap);
        free(f);
      }
    }
  }

  /* Repository files, walking `base` and each parent. They are collected
     deepest-first, then emitted in reverse so the repository root reads before
     the working directory and the most specific rules land last. `/` is a
     valid directory here only when it is the working directory itself. */
  char *deep[CONTEXT_MAX_FILES];
  int nd = 0;
  size_t bl = strlen(base);
  for (size_t i = bl; i > 0; i--) {
    if (i != bl && base[i] != '/') continue;
    char dir[PATH_MAX];
    if (i >= sizeof dir) continue;
    memcpy(dir, base, i);
    dir[i] = 0;
    char *f = context_find_file(dir);
    if (!f) continue;
    if (nd < CONTEXT_MAX_FILES)
      deep[nd++] = f;
    else
      free(f);
  }
  for (int i = nd - 1; i >= 0; i--) {
    count += append_file(&out, deep[i], cap);
    free(deep[i]);
  }

  if (count && out.n) {
    buf_adds(dst, "\n\nProject instructions (AGENTS.md, most specific last):");
    buf_add(dst, out.p, out.n);
  }
  buf_free(&out);
  return count;
}
