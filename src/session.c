/* session.c -- the session identity. See session.h. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "session.h"
#include "json.h"
#include "util.h"

static char g_id[33]; /* 32 hex + NUL */
static int g_restored;

const char *session_dir(void) {
  const char *e = getenv("CHAT_TRACE_DIR"); /* same base as traces */
  static char path[4096];
  if (e && *e) return e;
  const char *home = getenv("HOME");
  if (!home) return NULL;
  snprintf(path, sizeof path, "%s/.chat/sessions", home);
  return path;
}

void session_path(char *out, size_t cap, const char *dir, const char *id) {
  snprintf(out, cap, "%s/%s.json", dir, id);
}

/* mkdir -p, ignoring EEXIST. */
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

/* Is `s` a well-formed id: exactly 32 lowercase hex characters. */
static int valid_id(const char *s) {
  if (!s) return 0;
  size_t n = strlen(s);
  if (n != 32) return 0;
  for (size_t i = 0; i < n; i++)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
      return 0;
  return 1;
}

/* Write <id>.json. Best effort: a failure to write does not stop the run. */
static void write_meta(const char *dir, const char *id) {
  if (!dir) return;
  mkdir_p(dir);
  char path[4096];
  session_path(path, sizeof path, dir, id);
  FILE *f = fopen(path, "w");
  if (!f) return;
  time_t t = time(NULL);
  struct tm tm;
  char stamp[32];
  gmtime_r(&t, &tm);
  strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &tm);
  char *cwd = getcwd(NULL, 0);
  buf o = {0};
  buf_adds(&o, "{\"id\":");
  /* id is validated hex, so no escaping is needed. */
  buf_addf(&o, "\"%s\"", id);
  buf_addf(&o, ",\"started\":\"%s\"", stamp);
  buf_addf(&o, ",\"pid\":%d", (int)getpid());
  buf_adds(&o, ",\"cwd\":");
  buf b = {0};
  json_escape(&b, cwd ? cwd : "", cwd ? strlen(cwd) : 0);
  buf_addf(&o, "\"%s\"", b.p ? b.p : "");
  buf_free(&b);
  buf_adds(&o, "}\n");
  fwrite(o.p, 1, o.n, f);
  fclose(f);
  buf_free(&o);
  free(cwd);
}

void session_open(const char *want) {
  const char *env = getenv("CHAT_SESSION_ID");
  const char *src = (want && *want) ? want : (env && *env ? env : NULL);
  if (src && valid_id(src)) {
    snprintf(g_id, sizeof g_id, "%s", src);
    g_restored = 1;
  } else {
    /* Mint: 16 CSPRNG bytes as 32 hex chars. Only a CSPRNG failure falls
       back to time+pid, which is still unique for this machine. */
    unsigned char raw[16];
    if (rand_bytes(raw, sizeof raw) != 0) {
      /* Extremely unlikely; keep going with a time-based id. */
      unsigned long long mix = (unsigned long long)time(NULL) ^
                               ((unsigned long long)getpid() << 32);
      for (int i = 0; i < 16; i++) raw[i] = (unsigned char)(mix >> (i % 8 * 8));
    }
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
      g_id[i * 2] = hx[raw[i] >> 4];
      g_id[i * 2 + 1] = hx[raw[i] & 0xf];
    }
    g_id[32] = 0;
    g_restored = 0;
  }
  write_meta(session_dir(), g_id);
}

const char *session_id(void) { return g_id; }
int session_restored(void) { return g_restored; }
