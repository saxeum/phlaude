/* trace.c -- the session trace: JSONL, one line per request. See trace.h. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "json.h"
#include "trace.h"

const char *trace_dir(void) {
  static char path[4096];
  const char *e = getenv("CHAT_TRACE_DIR");
  if (e) {
    if (!*e) return NULL; /* set but empty: tracing off */
    snprintf(path, sizeof path, "%s", e);
  } else {
    const char *home = getenv("HOME");
    if (!home) return NULL;
    snprintf(path, sizeof path, "%s/.chat/sessions", home);
  }
  return path;
}

void trace_path(buf *out, const char *dir, long pid, long epoch) {
  buf_addf(out, "%s/%ld-%ld.jsonl", dir, pid, epoch);
}

/* mkdir -p: walk the path making each component, ignoring EEXIST. */
static void mkdir_p(const char *path) {
  char tmp[4096];
  snprintf(tmp, sizeof tmp, "%s", path);
  for (char *p = tmp + 1; *p; p++) {
    if (*p != '/') continue;
    *p = 0;
    mkdir(tmp, 0700);
    *p = '/';
  }
  mkdir(tmp, 0700);
}

/* One field of a record, as `"name":value`. Strings are escaped; numbers are
   emitted with enough precision to survive a replay. */
static void field_s(FILE *f, const char *name, const char *val) {
  buf b = {0};
  json_escape(&b, val, strlen(val));
  fprintf(f, "\"%s\":\"%s\"", name, b.p ? b.p : "");
  buf_free(&b);
}

static void field_sep(FILE *f, const char *name, const char *val, int *first) {
  if (!*first) fputc(',', f);
  *first = 0;
  field_s(f, name, val);
}

void trace_rec(FILE *f, const TraceRec *r) {
  int first = 1;
  fputc('{', f);
  field_sep(f, "kind", r->kind ? r->kind : "request", &first);
  if (!first) fputc(',', f);
  first = 0;
  fprintf(f, "\"turn\":%d,\"iter\":%d,\"ptok\":%ld,\"cached\":%ld,"
             "\"ctok\":%ld,\"rtok\":%ld,\"cost\":%.8f,\"ttft\":%.3f,"
             "\"tok_s\":%.2f,\"nmsgs\":%d,\"dropped\":%d,\"tools\":%d",
          r->turn, r->iter, r->ptok, r->cached, r->ctok, r->rtok,
          r->cost, r->ttft, r->tok_s, r->nmsgs, r->dropped, r->tools);
  fputs("}\n", f);
}

/* ---------------------------------------------------------------- lifecycle */

static FILE *g_f;
static char g_path[4096];

int trace_active(void) { return g_f != NULL; }
const char *trace_name(void) { return g_f ? g_path : ""; }

void trace_begin(void) {
  if (g_f) return;
  const char *dir = trace_dir();
  if (!dir) return;
  mkdir_p(dir);
  buf p = {0};
  trace_path(&p, dir, (long)getpid(), (long)time(NULL));
  FILE *f = fopen(p.p, "a");
  if (!f) {
    buf_free(&p);
    return;
  }
  snprintf(g_path, sizeof g_path, "%s", p.p);
  g_f = f;
  buf_free(&p);
}

void trace_write(const TraceRec *r) {
  if (!g_f) return;
  trace_rec(g_f, r);
  fflush(g_f); /* a crash mid-session must not lose the turns before it */
}

void trace_close(void) {
  if (!g_f) return;
  fclose(g_f);
  g_f = NULL;
  g_path[0] = 0;
}
