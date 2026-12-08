/* chat.c -- minimal, fast CLI chat agent.
 *
 * One model (deepseek-flash), one tool (bash), no permission checks.
 * Everything the model thinks, calls, and receives is echoed live:
 *   stdout : assistant text, and the tool's output as it happens
 *   stderr : reasoning, the command, timing, usage, exit status, log path
 *
 * Each bash call runs in a clean subshell with stdout+stderr captured in
 * order to a log file. The result handed back to the model keeps the first
 * and last 400 lines plus the log path. A command still running after
 * async_after_ms (default 120s) is left running in its own process group:
 * the call returns its pid and log path.
 *
 * build: make
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#define MODEL "deepseek-flash"
#define DEFAULT_BASE "https://api.deepseek.com/v1"
#define MAX_TOOL_CALLS 16
#define MAX_ITER 64
#define HEAD_LINES 400
#define TAIL_LINES 400
#define MAX_PART (200 * 1024) /* bytes returned per head/tail segment */
#define ASYNC_DEFAULT_MS 120000L

static const char *TOOL_DESC =
    "Run a command in the current workspace. Each call is a clean subshell "
    "starting in the working directory. stdout and stderr are captured in "
    "order in a log file; the result contains the first and last 400 lines "
    "plus the log path. A command still running after async_after_ms moves "
    "to the background and keeps running: the call returns its pid and log "
    "path. Inspect the log with tail, stop it with kill. There are no "
    "permission checks: the command runs immediately as the current user.";

/* ------------------------------------------------------------------ util */

typedef struct {
  char *p;
  size_t n, cap;
} buf;

static void die(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fputs("chat: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
  exit(1);
}

static void buf_reserve(buf *b, size_t need) {
  if (b->n + need + 1 <= b->cap) return;
  size_t nc = b->cap ? b->cap : 4096;
  while (nc < b->n + need + 1) nc *= 2;
  b->p = realloc(b->p, nc);
  if (!b->p) die("out of memory");
  b->cap = nc;
}

static void buf_add(buf *b, const char *s, size_t n) {
  if (!n) return;
  buf_reserve(b, n);
  memcpy(b->p + b->n, s, n);
  b->n += n;
  b->p[b->n] = 0;
}

static void buf_adds(buf *b, const char *s) { buf_add(b, s, strlen(s)); }

static void buf_addc(buf *b, char c) {
  buf_reserve(b, 1);
  b->p[b->n++] = c;
  b->p[b->n] = 0;
}

static void buf_addf(buf *b, const char *fmt, ...) {
  char tmp[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if (n > 0) buf_add(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static void buf_free(buf *b) {
  if (b->p) free(b->p);
  b->p = NULL;
  b->n = b->cap = 0;
}

static char *xstrdup(const char *s) {
  char *p = strdup(s);
  if (!p) die("out of memory");
  return p;
}

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void put_utf8(buf *o, unsigned cp) {
  char t[4];
  if (cp < 0x80) {
    t[0] = (char)cp;
    buf_add(o, t, 1);
  } else if (cp < 0x800) {
    t[0] = (char)(0xC0 | (cp >> 6));
    t[1] = (char)(0x80 | (cp & 0x3F));
    buf_add(o, t, 2);
  } else if (cp < 0x10000) {
    t[0] = (char)(0xE0 | (cp >> 12));
    t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    t[2] = (char)(0x80 | (cp & 0x3F));
    buf_add(o, t, 3);
  } else {
    t[0] = (char)(0xF0 | (cp >> 18));
    t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    t[3] = (char)(0x80 | (cp & 0x3F));
    buf_add(o, t, 4);
  }
}

/* ---- tiny JSON reader (enough for what the API sends) ---- */

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return 0;
}

/* Decode n bytes of an already-delimited JSON string body into o. */
static void jdec(buf *o, const char *s, size_t n) {
  const char *e = s + n;
  while (s < e) {
    unsigned char c = (unsigned char)*s++;
    if (c != '\\') {
      buf_addc(o, (char)c);
      continue;
    }
    if (s >= e) break;
    char esc = *s++;
    switch (esc) {
      case 'n': buf_addc(o, '\n'); break;
      case 't': buf_addc(o, '\t'); break;
      case 'r': buf_addc(o, '\r'); break;
      case 'b': buf_addc(o, '\b'); break;
      case 'f': buf_addc(o, '\f'); break;
      case '"': case '\\': case '/': buf_addc(o, esc); break;
      case 'u': {
        unsigned cp = 0;
        for (int k = 0; k < 4 && s < e; k++) cp = cp * 16u + (unsigned)hexval(*s++);
        if (cp >= 0xD800 && cp <= 0xDBFF && e - s >= 6 && s[0] == '\\' && s[1] == 'u') {
          unsigned lo = 0;
          for (int k = 0; k < 4; k++) lo = lo * 16u + (unsigned)hexval(s[2 + k]);
          if (lo >= 0xDC00 && lo <= 0xDFFF) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
            s += 6;
          }
        }
        put_utf8(o, cp);
        break;
      }
      default: buf_addc(o, esc);
    }
  }
}

/* q points at an opening quote; returns the byte just past the closing one. */
static const char *jspan(const char *q, size_t *len) {
  if (!q || *q != '"') return NULL;
  const char *p = q + 1;
  while (*p) {
    if (*p == '\\') {
      if (!p[1]) return NULL;
      p += 2;
      continue;
    }
    if (*p == '"') {
      *len = (size_t)(p - q - 1);
      return p + 1;
    }
    p++;
  }
  return NULL;
}

/* Value part of a key, with whitespace after the colon skipped. */
static const char *jkey(const char *j, const char *pat) {
  const char *p = strstr(j, pat);
  if (!p) return NULL;
  p += strlen(pat);
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  return p;
}

/* pat is like "\"content\":"; val/len receive the raw (still escaped) body. */
static const char *jfield(const char *j, const char *pat, const char **val, size_t *len) {
  const char *p = strstr(j, pat);
  if (!p) return NULL;
  const char *v = p + strlen(pat);
  while (*v == ' ' || *v == '\t') v++;
  if (*v != '"') return NULL;
  const char *end = jspan(v, len);
  if (!end) return NULL;
  if (val) *val = v + 1;
  return end;
}

static long jnum(const char *j, const char *pat, long dflt) {
  const char *p = strstr(j, pat);
  if (!p) return dflt;
  return strtol(p + strlen(pat), NULL, 10);
}

static void json_escape(buf *o, const char *s, size_t n) {
  const char *e = s + n;
  while (s < e) {
    unsigned char c = (unsigned char)*s++;
    switch (c) {
      case '"': buf_add(o, "\\\"", 2); break;
      case '\\': buf_add(o, "\\\\", 2); break;
      case '\n': buf_add(o, "\\n", 2); break;
      case '\r': buf_add(o, "\\r", 2); break;
      case '\t': buf_add(o, "\\t", 2); break;
      case '\b': buf_add(o, "\\b", 2); break;
      case '\f': buf_add(o, "\\f", 2); break;
      default:
        if (c < 0x20) buf_addf(o, "\\u%04x", c);
        else buf_addc(o, (char)c);
    }
  }
}

/* ------------------------------------------------------------------ state */

static int g_tty = 0; /* stderr is a terminal */
#define C_DIM (g_tty ? "\033[2m" : "")
#define C_RST (g_tty ? "\033[0m" : "")
#define C_TOOL (g_tty ? "\033[1;36m" : "")
#define C_ERR (g_tty ? "\033[1;31m" : "")
#define C_USER (g_tty ? "\033[1;32m" : "")

/* fprintf to stderr wrapped in a colour (NULL = none). */
static void ewf(const char *color, const char *fmt, ...) {
  if (color) fputs(color, stderr);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  if (color) fputs(C_RST, stderr);
}

typedef struct {
  char *id;
  char *name;
  buf args; /* raw, still JSON-escaped: re-emitted verbatim */
} ToolCall;

typedef struct {
  char *role;
  char *content;      /* NULL allowed for assistant-with-tool-calls */
  char *reasoning;    /* assistant only */
  ToolCall *tcs;      /* assistant only */
  int ntc;
  char *tool_call_id; /* tool only */
} Msg;

static Msg *g_msg;
static int g_nmsg, g_cap_msg;

static Msg *push_msg(const char *role) {
  if (g_nmsg == g_cap_msg) {
    g_cap_msg = g_cap_msg ? g_cap_msg * 2 : 32;
    g_msg = realloc(g_msg, (size_t)g_cap_msg * sizeof *g_msg);
    if (!g_msg) die("out of memory");
  }
  Msg *m = &g_msg[g_nmsg++];
  memset(m, 0, sizeof *m);
  m->role = xstrdup(role);
  return m;
}

typedef struct {
  buf content;
  buf reasoning;
  ToolCall tc[MAX_TOOL_CALLS];
  int ntc;
  char finish_reason[32];
  buf line;    /* partial SSE line */
  buf raw;     /* non-SSE response body */
  long ptok, ctok, rtok, cached;
  int have_usage;
  int have_content, have_reasoning, need_nl;
  double t0, t_first;
  int done;
} Stream;

static void stream_free(Stream *st) {
  buf_free(&st->content);
  buf_free(&st->reasoning);
  buf_free(&st->line);
  buf_free(&st->raw);
  for (int i = 0; i < st->ntc; i++) {
    free(st->tc[i].id);
    free(st->tc[i].name);
    buf_free(&st->tc[i].args);
  }
}

/* ------------------------------------------------------------------- curl */

static CURL *g_curl;
static buf g_body;
static const char *g_quiet_reasoning;

static void show_reasoning(Stream *st, const char *v, size_t n) {
  if (g_quiet_reasoning) return;
  if (!st->have_reasoning) {
    st->have_reasoning = 1;
    fprintf(stderr, "%s\n[thinking] %s", C_DIM, C_RST);
  }
  size_t prev = st->reasoning.n;
  jdec(&st->reasoning, v, n);
  fwrite(st->reasoning.p + prev, 1, st->reasoning.n - prev, stderr);
  fflush(stderr);
  st->need_nl = 1;
}

static void handle_chunk(Stream *st, const char *j) {
  const char *v;
  size_t n;

  if (jfield(j, "\"reasoning_content\":", &v, &n)) show_reasoning(st, v, n);

  if (jfield(j, "\"content\":", &v, &n)) {
    size_t prev = st->content.n;
    jdec(&st->content, v, n);
    if (st->content.n > prev) {
      if (!st->have_content) {
        st->have_content = 1;
        if (st->have_reasoning && !g_quiet_reasoning) fputc('\n', stderr);
        st->need_nl = 0;
      }
      fwrite(st->content.p + prev, 1, st->content.n - prev, stdout);
      fflush(stdout);
    }
  }

  const char *tc = strstr(j, "\"tool_calls\":");
  if (tc) {
    int idx = 0;
    const char *ip = strstr(tc, "\"index\":");
    if (ip) idx = (int)strtol(ip + 8, NULL, 10);
    if (idx < 0) idx = 0;
    if (idx >= MAX_TOOL_CALLS) idx = MAX_TOOL_CALLS - 1;
    while (st->ntc <= idx) memset(&st->tc[st->ntc++], 0, sizeof(ToolCall));
    ToolCall *t = &st->tc[idx];

    if (!t->id && jfield(tc, "\"id\":", &v, &n)) {
      buf b = {0};
      jdec(&b, v, n);
      t->id = b.p ? b.p : xstrdup("");
    }
    if (!t->name && jfield(tc, "\"name\":", &v, &n)) {
      buf b = {0};
      jdec(&b, v, n);
      t->name = b.p ? b.p : xstrdup("");
    }
    if (jfield(tc, "\"arguments\":", &v, &n)) buf_add(&t->args, v, n);
  }

  if (jfield(j, "\"finish_reason\":", &v, &n)) {
    buf b = {0};
    jdec(&b, v, n);
    snprintf(st->finish_reason, sizeof st->finish_reason, "%s", b.p ? b.p : "");
    buf_free(&b);
  }

  const char *u = jkey(j, "\"usage\":");
  if (u && *u == '{') {
    st->have_usage = 1;
    st->ptok = jnum(u, "\"prompt_tokens\":", st->ptok);
    st->ctok = jnum(u, "\"completion_tokens\":", st->ctok);
    st->rtok = jnum(u, "\"reasoning_tokens\":", st->rtok);
    st->cached = jnum(u, "\"cached_tokens\":", st->cached);
  }
}

static void handle_line(Stream *st) {
  if (st->line.n == 0 || !st->line.p) return;
  if (st->line.p[st->line.n - 1] == '\r') st->line.n--;
  st->line.p[st->line.n] = 0;

  if (st->line.n >= 6 && !memcmp(st->line.p, "data: ", 6)) {
    const char *j = st->line.p + 6;
    if (!strcmp(j, "[DONE]")) {
      st->done = 1;
      return;
    }
    if (!st->t_first) st->t_first = now_s();
    if (*j == '{') handle_chunk(st, j);
    return;
  }
  if (st->line.n >= 6 && !memcmp(st->line.p, "event:", 6)) return;
  if (st->line.p[0] == ':') return; /* SSE comment / keepalive */
  buf_add(&st->raw, st->line.p, st->line.n);
  buf_addc(&st->raw, '\n');
}

static size_t sse_write(char *ptr, size_t sz, size_t nm, void *ud) {
  Stream *st = ud;
  size_t n = sz * nm;
  while (n) {
    const char *nl = memchr(ptr, '\n', n);
    size_t chunk = nl ? (size_t)(nl - ptr) : n;
    if (chunk) buf_add(&st->line, ptr, chunk);
    if (!nl) break;
    handle_line(st);
    st->line.n = 0;
    if (st->line.p) st->line.p[0] = 0;
    ptr += chunk + 1;
    n -= chunk + 1;
  }
  return sz * nm;
}

static int stream_request(Stream *st) {
  g_body.n = 0;
  if (g_body.p) g_body.p[0] = 0;

  buf_adds(&g_body, "{\"model\":\"" MODEL "\",\"stream\":true,"
                    "\"stream_options\":{\"include_usage\":true},\"messages\":[");
  for (int i = 0; i < g_nmsg; i++) {
    Msg *m = &g_msg[i];
    if (i) buf_addc(&g_body, ',');
    buf_adds(&g_body, "{\"role\":\"");
    buf_adds(&g_body, m->role);
    buf_addc(&g_body, '"');
    if (m->content) {
      buf_adds(&g_body, ",\"content\":\"");
      json_escape(&g_body, m->content, strlen(m->content));
      buf_addc(&g_body, '"');
    } else {
      buf_adds(&g_body, ",\"content\":null");
    }
    if (m->reasoning && *m->reasoning) {
      buf_adds(&g_body, ",\"reasoning_content\":\"");
      json_escape(&g_body, m->reasoning, strlen(m->reasoning));
      buf_addc(&g_body, '"');
    }
    if (m->tcs && m->ntc) {
      buf_adds(&g_body, ",\"tool_calls\":[");
      for (int k = 0; k < m->ntc; k++) {
        ToolCall *t = &m->tcs[k];
        if (k) buf_addc(&g_body, ',');
        buf_adds(&g_body, "{\"id\":\"");
        json_escape(&g_body, t->id ? t->id : "", t->id ? strlen(t->id) : 0);
        buf_adds(&g_body, "\",\"type\":\"function\",\"function\":{\"name\":\"");
        json_escape(&g_body, t->name ? t->name : "bash", t->name ? strlen(t->name) : 4);
        buf_adds(&g_body, "\",\"arguments\":\"");
        buf_add(&g_body, t->args.p ? t->args.p : "", t->args.n); /* already escaped */
        buf_adds(&g_body, "\"}}");
      }
      buf_addc(&g_body, ']');
    }
    if (m->tool_call_id) {
      buf_adds(&g_body, ",\"tool_call_id\":\"");
      json_escape(&g_body, m->tool_call_id, strlen(m->tool_call_id));
      buf_addc(&g_body, '"');
    }
    buf_addc(&g_body, '}');
  }
  buf_adds(&g_body, "],\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"bash\","
                    "\"description\":\"");
  json_escape(&g_body, TOOL_DESC, strlen(TOOL_DESC));
  buf_adds(&g_body,
           "\",\"parameters\":{\"type\":\"object\",\"properties\":{"
           "\"command\":{\"type\":\"string\",\"description\":\"The command to run.\"},"
           "\"description\":{\"type\":\"string\",\"description\":\"Short summary "
           "of what the command does.\"},"
           "\"async_after_ms\":{\"type\":\"integer\",\"description\":\"Move the "
           "command to the background if it is still running after this many "
           "milliseconds (default 120000).\"}},"
           "\"required\":[\"command\",\"description\"],\"additionalProperties\":false}}}]}");

  curl_easy_setopt(g_curl, CURLOPT_POSTFIELDS, g_body.p);
  curl_easy_setopt(g_curl, CURLOPT_POSTFIELDSIZE, (long)g_body.n);
  curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, st);

  CURLcode rc = curl_easy_perform(g_curl);
  if (st->line.n) handle_line(st); /* flush a final line sent without \n */
  long http = 0;
  curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &http);
  st->done = 1;

  if (rc != CURLE_OK) {
    ewf(C_ERR, "[curl] %s\n", curl_easy_strerror(rc));
    if (st->raw.n) fprintf(stderr, "%s\n", st->raw.p);
    return -1;
  }
  if (http != 200) {
    ewf(C_ERR, "[http %ld]\n", http);
    if (st->raw.n) fprintf(stderr, "%s\n", st->raw.p);
    else if (st->content.n) fprintf(stderr, "%s\n", st->content.p);
    return -1;
  }
  return 0;
}

/* -------------------------------------------------------------------- tool */

typedef struct {
  char *command;
  char *description;
  long async_ms;
} BashArgs;

static int parse_bash_args(const char *json, BashArgs *a) {
  const char *v;
  size_t n;
  memset(a, 0, sizeof *a);
  a->async_ms = ASYNC_DEFAULT_MS;
  if (jfield(json, "\"command\":", &v, &n)) {
    buf b = {0};
    jdec(&b, v, n);
    a->command = b.p ? b.p : xstrdup("");
  }
  if (jfield(json, "\"description\":", &v, &n)) {
    buf b = {0};
    jdec(&b, v, n);
    a->description = b.p ? b.p : xstrdup("");
  }
  const char *p = jkey(json, "\"async_after_ms\":");
  if (p) a->async_ms = strtol(p, NULL, 10);
  return a->command != NULL;
}

/* Directory for command logs, created once. */
static const char *log_dir(void) {
  static char path[4096];
  if (!path[0]) {
    const char *t = getenv("TMPDIR");
    snprintf(path, sizeof path, "%s/chat-bash", (t && *t) ? t : "/tmp");
    if (mkdir(path, 0700) && errno != EEXIST)
      snprintf(path, sizeof path, "%s", (t && *t) ? t : "/tmp");
  }
  return path;
}

/* Copy [from,to) of a log into out, echoing nothing (already shown live). */
static void emit_range(int fd, off_t from, off_t to, buf *out) {
  if (to <= from) return;
  if (lseek(fd, from, SEEK_SET) < 0) return;
  char b[65536];
  size_t written = 0;
  off_t left = to - from;
  while (left > 0) {
    size_t want = left < (off_t)sizeof b ? (size_t)left : sizeof b;
    ssize_t r = read(fd, b, want);
    if (r <= 0) break;
    size_t keep = (size_t)r;
    if (written + keep > MAX_PART) {
      keep = MAX_PART - written;
      buf_add(out, b, keep);
      buf_adds(out, "\n[part truncated; read the log file]\n");
      return;
    }
    buf_add(out, b, keep);
    written += keep;
    left -= r;
  }
  if (out->n && out->p[out->n - 1] != '\n') buf_addc(out, '\n');
}

/* First 400 and last 400 lines of the log, plus the log path. Returns lines. */
static long log_summary(int fd, const char *path, buf *out) {
  struct stat sb;
  off_t size = fstat(fd, &sb) == 0 ? sb.st_size : 0;
  if (size <= 0) return 0;

  off_t ring[TAIL_LINES];
  int rn = 0, ri = 0;
  long total = 0;
  off_t line_start = 0, head_end = -1, pos = 0;
  char b[65536];
  ssize_t r;

  if (lseek(fd, 0, SEEK_SET) < 0) return 0;
  while ((r = read(fd, b, sizeof b)) > 0) {
    for (ssize_t i = 0; i < r; i++) {
      if (b[i] != '\n') continue;
      total++;
      if (total == HEAD_LINES) head_end = pos + i + 1;
      ring[ri] = line_start;
      ri = (ri + 1) % TAIL_LINES;
      if (rn < TAIL_LINES) rn++;
      line_start = pos + i + 1;
    }
    pos += r;
  }
  if (line_start < size) { /* final line without a newline */
    total++;
    if (total == HEAD_LINES) head_end = size;
    ring[ri] = line_start;
    ri = (ri + 1) % TAIL_LINES;
    if (rn < TAIL_LINES) rn++;
  }
  if (!total) return 0;

  off_t tail_start = 0;
  if (rn) tail_start = (rn < TAIL_LINES) ? ring[0] : ring[ri];

  if (total <= HEAD_LINES + TAIL_LINES) {
    emit_range(fd, 0, size, out);
  } else {
    emit_range(fd, 0, head_end, out);
    buf_addf(out, "[... %ld lines omitted; full log: %s]\n",
             total - HEAD_LINES - TAIL_LINES, path);
    emit_range(fd, tail_start, size, out);
  }
  return total;
}

static void drain_to(int fd, char *b, size_t bn) {
  if (fd < 0) return;
  ssize_t r;
  while ((r = read(fd, b, bn)) > 0) (void)!write(1, b, (size_t)r);
}

/* Run cmd; echo its output live, collect head/tail into out. */
static void run_bash(const char *cmd, long async_ms, const char *logpath, buf *out) {
  int logfd = open(logpath, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
  if (logfd < 0) {
    buf_addf(out, "[chat: cannot create log %s: %s]\n", logpath, strerror(errno));
    return;
  }
  while (waitpid(-1, NULL, WNOHANG) > 0) {} /* reap earlier background jobs */

  double t0 = now_s();
  pid_t pid = fork();
  if (pid == 0) {
    setpgid(0, 0); /* own process group: outlives chat, survives ^C */
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) { dup2(devnull, 0); close(devnull); }
    dup2(logfd, 1);
    dup2(logfd, 2);
    close(logfd);
    execl("/bin/bash", "bash", "-c", cmd, (char *)NULL);
    _exit(127);
  }
  close(logfd);
  if (pid < 0) {
    buf_addf(out, "[chat: fork failed: %s]\n", strerror(errno));
    return;
  }

  int fd = open(logpath, O_RDONLY | O_CLOEXEC);
  char b[65536];
  int status = 0, alive = 1;
  double deadline = async_ms > 0 ? t0 + (double)async_ms / 1000.0 : 0.0;

  for (;;) {
    drain_to(fd, b, sizeof b);
    if (waitpid(pid, &status, WNOHANG) == pid) {
      drain_to(fd, b, sizeof b);
      alive = 0;
      break;
    }
    if (deadline > 0 && now_s() >= deadline) break;
    /* short waits keep the live echo snappy; long ones keep a slow command
       from spinning the CPU */
    long nap_ms = (now_s() - t0) < 0.25 ? 4 : 20;
    struct timespec ts = {0, nap_ms * 1000 * 1000};
    nanosleep(&ts, NULL);
  }

  long ms = (long)((now_s() - t0) * 1000.0);
  if (alive) {
    buf_addf(out, "[still running after %ldms: pid %d, log %s]\n", ms, (int)pid,
             logpath);
    buf_addf(out, "[inspect: tail -n 100 %s | stop: kill %d]\n", logpath, (int)pid);
    if (fd >= 0) log_summary(fd, logpath, out);
    ewf(C_DIM, "[still running: pid %d | log %s]\n", (int)pid, logpath);
  } else {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    long lines = fd >= 0 ? log_summary(fd, logpath, out) : 0;
    if (!out->n) buf_adds(out, "(no output)\n");
    buf_addf(out, "[exit %d in %ldms, %ld lines, log %s]\n", code, ms, lines,
             logpath);
    ewf(C_DIM, "[exit %d in %ldms | %ld lines | %s]\n", code, ms, lines, logpath);
  }
  if (fd >= 0) close(fd);
  fflush(stdout);
  fflush(stderr);
}

/* ------------------------------------------------------------------- loop */

static void print_stats(Stream *st) {
  double dt = now_s() - st->t0;
  double ttft = st->t_first ? st->t_first - st->t0 : 0.0;
  if (st->need_nl) {
    fputc('\n', stderr);
    st->need_nl = 0;
  }
  ewf(C_DIM,
      "[%.2fs | ttft %.2fs | in %ld (cached %ld) | out %ld (think %ld)]\n", dt,
      ttft, st->ptok, st->cached, st->ctok, st->rtok);
  if (st->finish_reason[0] && strcmp(st->finish_reason, "stop") &&
      strcmp(st->finish_reason, "tool_calls"))
    ewf(C_ERR, "[finish_reason %s]\n", st->finish_reason);
}

static void run_tool_turn(Msg *m) {
  /* push_msg may realloc g_msg: take the tool list before pushing anything */
  ToolCall *tcs = m->tcs;
  int ntc = m->ntc;
  static int seq;

  for (int k = 0; k < ntc; k++) {
    ToolCall *t = &tcs[k];
    buf decoded = {0};
    if (t->args.n) jdec(&decoded, t->args.p, t->args.n);

    buf result = {0};
    BashArgs a;
    if (!decoded.p || !parse_bash_args(decoded.p, &a)) {
      ewf(C_ERR, "[bash] bad arguments: %s\n", decoded.p ? decoded.p : "");
      buf_addf(&result, "[error] could not parse arguments: %s\n",
               decoded.p ? decoded.p : "");
    } else {
      char logpath[4200];
      snprintf(logpath, sizeof logpath, "%s/%d-%d.log", log_dir(), (int)getpid(),
               ++seq);
      fprintf(stderr, "%s\n[bash] %s\n", C_TOOL, a.description ? a.description : "");
      fprintf(stderr, "$ %s%s", a.command, C_RST);
      fputc('\n', stderr);
      fflush(stderr);
      run_bash(a.command, a.async_ms, logpath, &result);
      free(a.command);
      free(a.description);
    }

    Msg *tm = push_msg("tool");
    tm->tool_call_id = t->id ? xstrdup(t->id) : xstrdup("");
    tm->content = result.p ? result.p : xstrdup("(no output)\n");
    buf_free(&decoded);
  }
}

/* Run one user turn to completion (tool loop). Returns 0 on success. */
static int agent_turn(void) {
  for (int iter = 0; iter < MAX_ITER; iter++) {
    Stream st;
    memset(&st, 0, sizeof st);
    st.t0 = now_s();

    if (stream_request(&st) != 0) {
      stream_free(&st);
      return -1;
    }

    Msg *m = push_msg("assistant");
    int ntc = st.ntc;    ToolCall *tcs = NULL;
    if (ntc) {
      tcs = calloc((size_t)ntc, sizeof(ToolCall));
      if (!tcs) die("out of memory");
      memcpy(tcs, st.tc, (size_t)ntc * sizeof(ToolCall));
      memset(st.tc, 0, (size_t)ntc * sizeof(ToolCall));
    }
    m->content = st.content.p ? st.content.p : NULL;
    st.content = (buf){0};
    m->reasoning = st.reasoning.p ? st.reasoning.p : NULL;
    st.reasoning = (buf){0};
    m->tcs = tcs;
    m->ntc = ntc;

    if (m->content && *m->content) {
      size_t L = strlen(m->content);
      if (m->content[L - 1] != '\n') fputc('\n', stdout);
      fflush(stdout);
    }

    print_stats(&st);
    buf_free(&st.line);
    buf_free(&st.raw);
    st.line = (buf){0};
    st.raw = (buf){0};

    if (!ntc) {
      stream_free(&st);
      if (!m->content || !*m->content) {
        ewf(C_ERR, "[empty response]\n");
        return -1;
      }
      return 0;
    }

    run_tool_turn(m);
    stream_free(&st);
  }
  ewf(C_ERR, "[stopped: %d tool iterations]\n", MAX_ITER);
  return -1;
}

/* -------------------------------------------------------------- bootstrap */

static char *env_file_get(const char *path, const char *name) {
  FILE *f = fopen(path, "r");
  if (!f) return NULL;
  char *line = NULL, *ret = NULL;
  size_t cap = 0, nl = strlen(name);
  while (getline(&line, &cap, f) > 0) {
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '#') continue;
    if (!strncmp(p, "export ", 7)) p += 7;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, name, nl) || p[nl] != '=') continue;
    char *v = p + nl + 1;
    size_t vn = strlen(v);
    while (vn && (v[vn - 1] == '\n' || v[vn - 1] == '\r' || v[vn - 1] == ' ' ||
                  v[vn - 1] == '\t'))
      v[--vn] = 0;
    if (*v == '"' || *v == '\'') {
      char q = *v++;
      vn = strlen(v);
      if (vn && v[vn - 1] == q) v[vn - 1] = 0;
    }
    if (*v) ret = xstrdup(v);
    break;
  }
  free(line);
  fclose(f);
  return ret;
}

static void setup_curl(const char *base, const char *key) {
  g_curl = curl_easy_init();
  if (!g_curl) die("curl_easy_init failed");

  static char auth[512];
  snprintf(auth, sizeof auth, "Authorization: Bearer %s", key);
  struct curl_slist *h = NULL;
  h = curl_slist_append(h, "Content-Type: application/json");
  h = curl_slist_append(h, "Accept: text/event-stream");
  h = curl_slist_append(h, auth);

  static char url[1024];
  snprintf(url, sizeof url, "%s/chat/completions", base);

  curl_easy_setopt(g_curl, CURLOPT_URL, url);
  curl_easy_setopt(g_curl, CURLOPT_HTTPHEADER, h);
  curl_easy_setopt(g_curl, CURLOPT_POST, 1L);
  curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, sse_write);
  curl_easy_setopt(g_curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(g_curl, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(g_curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
  curl_easy_setopt(g_curl, CURLOPT_BUFFERSIZE, (long)(1 << 16));
  curl_easy_setopt(g_curl, CURLOPT_TCP_FASTOPEN, 1L);
}

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);
  g_tty = isatty(2);

  int quiet = 0, one_shot = 0;
  buf prompt = {0};
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-q") || !strcmp(argv[i], "--quiet")) quiet = 1;
    else {
      if (prompt.n) buf_addc(&prompt, ' ');
      buf_adds(&prompt, argv[i]);
      one_shot = 1;
    }
  }
  g_quiet_reasoning = quiet ? "" : NULL;

  const char *key = getenv("DEEPSEEK_API_KEY");
  char *keybuf = NULL;
  if (!key || !*key) {
    const char *home = getenv("HOME");
    char path[4096];
    snprintf(path, sizeof path, "%s/.env", home ? home : ".");
    keybuf = env_file_get(path, "DEEPSEEK_API_KEY");
    if (!keybuf) die("DEEPSEEK_API_KEY not set and not found in %s", path);
    key = keybuf;
  }
  const char *base = getenv("DEEPSEEK_API_BASE");
  if (!base || !*base) base = DEFAULT_BASE;

  if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) die("curl_global_init failed");
  setup_curl(base, key);

  /* system prompt: stable prefix, so the prompt cache keeps hitting */
  char *cwd = getcwd(NULL, 0);
  {
    char sys[2048];
    time_t t = time(NULL);
    char date[64];
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(date, sizeof date, "%Y-%m-%d", &tm);
    snprintf(sys, sizeof sys,
             "You are a command-line coding agent. You have exactly one tool: "
             "bash. Commands you send run immediately as the current user with "
             "no permission checks, so choose them yourself and never ask the "
             "user to run anything. Prefer reading files and running commands "
             "over guessing. Keep your prose terse; the human reads it in a "
             "terminal. Working directory: %s. OS: Linux. Date: %s.",
             cwd ? cwd : "?", date);
    Msg *m = push_msg("system");
    m->content = xstrdup(sys);
  }
  free(cwd);

  int rc = 0;
  if (one_shot) {
    ewf(C_DIM, "[%s via %s | tool: bash]\n", MODEL, base);
    Msg *m = push_msg("user");
    m->content = prompt.p;
    prompt = (buf){0};
    rc = agent_turn();
  } else {
    char *line = NULL;
    size_t cap = 0;
    for (;;) {
      if (isatty(0)) {
        fprintf(stdout, "%s\n> %s", C_USER, C_RST);
        fflush(stdout);
      }
      ssize_t r = getline(&line, &cap, stdin);
      if (r <= 0) break;
      while (r && (line[r - 1] == '\n' || line[r - 1] == '\r')) line[--r] = 0;
      if (!r) continue;
      if (!strcmp(line, "/exit") || !strcmp(line, "/quit") || !strcmp(line, "exit")) break;
      if (!strcmp(line, "/reset")) {
        for (int i = 1; i < g_nmsg; i++) {
          free(g_msg[i].role);
          free(g_msg[i].content);
          free(g_msg[i].reasoning);
          free(g_msg[i].tool_call_id);
          if (g_msg[i].tcs) {
            for (int k = 0; k < g_msg[i].ntc; k++) {
              free(g_msg[i].tcs[k].id);
              free(g_msg[i].tcs[k].name);
              buf_free(&g_msg[i].tcs[k].args);
            }
            free(g_msg[i].tcs);
          }
        }
        g_nmsg = 1;
        ewf(C_DIM, "[history cleared]\n");
        continue;
      }
      if (isatty(0))
        ewf(C_DIM, "[%s via %s | tool: bash]\n", MODEL, base);
      Msg *m = push_msg("user");
      m->content = xstrdup(line);
      if (agent_turn() != 0) rc = 1;
    }
    free(line);
  }

  curl_easy_cleanup(g_curl);
  curl_global_cleanup();
  return rc ? 1 : 0;
}
