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
 * ESC interrupts a turn (the stream, or the running command) and returns to
 * the prompt. Under the prompt sits a three-line footer: cwd, session
 * counters (tokens, cache, cost, context), and the last turn's speed.
 *
 * build: make
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <langinfo.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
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
static int g_ui = 0;  /* stdin+stdout+stderr are all terminals: draw the bar */
#define C_DIM (g_tty ? "\033[2m" : "")
#define C_RST (g_tty ? "\033[0m" : "")
#define C_TOOL (g_tty ? "\033[1;36m" : "")
#define C_ERR (g_tty ? "\033[1;31m" : "")
#define C_USER (g_tty ? "\033[1;32m" : "")

/* ---------------------------------------------------------------- terminal */

static int g_cbreak;
static struct termios g_tio;
static volatile sig_atomic_t g_cancel;

static void tty_restore(void) {
  if (!g_cbreak) return;
  tcsetattr(0, TCSAFLUSH, &g_tio);
  g_cbreak = 0;
}

static void on_sigint(int sig) {
  (void)sig;
  g_cancel = 1;
}

/* Non-canonical, no echo: a lone ESC reaches us without a newline. */
static void tty_cbreak(void) {
  if (g_cbreak || !isatty(0)) return;
  if (tcgetattr(0, &g_tio) < 0) return;
  struct termios t = g_tio;
  t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
  t.c_cc[VMIN] = 1;
  t.c_cc[VTIME] = 0;
  if (tcsetattr(0, TCSAFLUSH, &t) == 0) g_cbreak = 1;
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_sigint;
  sigaction(SIGINT, &sa, NULL);
}

static void tty_cooked(void) {
  tty_restore();
  signal(SIGINT, SIG_DFL);
}

/* Consume one pending key, if any. ESC sets *esc. Returns 1 if consumed. */
static int key_poll(int timeout_ms, int *esc) {
  if (!isatty(0)) return 0;
  struct pollfd p;
  p.fd = 0;
  p.events = POLLIN;
  p.revents = 0;
  if (poll(&p, 1, timeout_ms) <= 0) return 0;
  unsigned char c;
  if (read(0, &c, 1) != 1) return 0;
  if (c == 27) *esc = 1;
  return 1;
}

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
  double t0, t_first, t_last;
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
static CURLM *g_multi;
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
  st->t_last = now_s();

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

  CURLMcode mc = curl_multi_add_handle(g_multi, g_curl);
  if (mc != CURLM_OK) {
    ewf(C_ERR, "[curl] %s\n", curl_multi_strerror(mc));
    return -1;
  }

  int running = 1, cancelled = 0;
  while (running && !cancelled) {
    mc = curl_multi_perform(g_multi, &running);
    if (mc != CURLM_OK) {
      ewf(C_ERR, "[curl] %s\n", curl_multi_strerror(mc));
      break;
    }
    if (!running) break;
    if (g_cancel) {
      cancelled = 1;
      break;
    }

    /* wait on the transfer, and on stdin so ESC lands mid-stream */
    struct curl_waitfd wfd;
    memset(&wfd, 0, sizeof wfd);
    unsigned nfd = 0;
    if (g_cbreak) {
      wfd.fd = 0;
      wfd.events = CURL_WAIT_POLLIN;
      nfd = 1;
    }
    int numfds = 0;
    mc = curl_multi_poll(g_multi, &wfd, nfd, 100, &numfds);
    if (mc != CURLM_OK) {
      ewf(C_ERR, "[curl] %s\n", curl_multi_strerror(mc));
      break;
    }
    if (g_cancel) {
      cancelled = 1;
      break;
    }
    if (nfd && (wfd.revents & CURL_WAIT_POLLIN)) {
      int esc = 0;
      key_poll(0, &esc);
      if (esc) cancelled = 1;
    }
  }
  curl_multi_remove_handle(g_multi, g_curl);
  if (st->line.n) handle_line(st); /* flush a final line sent without \n */
  st->done = 1;
  if (cancelled) return -2;

  long http = 0;
  curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &http);

  if (mc != CURLM_OK) return -1;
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
static int run_bash(const char *cmd, long async_ms, const char *logpath, buf *out) {
  int logfd = open(logpath, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
  if (logfd < 0) {
    buf_addf(out, "[chat: cannot create log %s: %s]\n", logpath, strerror(errno));
    return 0;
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
    return 0;
  }

  int fd = open(logpath, O_RDONLY | O_CLOEXEC);
  char b[65536];
  int status = 0, alive = 1, interrupted = 0;
  double deadline = async_ms > 0 ? t0 + (double)async_ms / 1000.0 : 0.0;

  for (;;) {
    drain_to(fd, b, sizeof b);
    int esc = 0;
    if (key_poll(0, &esc) && esc) g_cancel = 1;
    if (g_cancel) {
      interrupted = 1;
      break;
    }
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
  if (interrupted) {
    kill(-pid, SIGTERM);
    int done = 0;
    for (int i = 0; i < 100 && !done; i++) {
      if (waitpid(pid, &status, WNOHANG) == pid) done = 1;
      else {
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
      }
    }
    if (!done) {
      kill(-pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    buf_addf(out, "[interrupted by user after %ldms: killed process group %d]\n",
             ms, (int)pid);
    if (fd >= 0) log_summary(fd, logpath, out);
    buf_addf(out, "[log: %s]\n", logpath);
    ewf(C_ERR, "[interrupted: killed %d after %ldms]\n", (int)pid, ms);
    if (fd >= 0) close(fd);
    fflush(stdout);
    fflush(stderr);
    return 1;
  }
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
  return 0;
}

/* ------------------------------------------------------------------- loop */

typedef struct {
  double t0, elapsed, ttft, gen; /* gen: seconds spent generating tokens */
  long ptok, ctok, rtok, cached;
  int reqs, calls;
} TurnStats;

/* Session counters for the footer. */
static struct {
  long in, out, reason, cached, ctx; /* tokens; ctx = last prompt size */
  double cost;
  double ttft, tok_s;
  long turn_out;
  int cancelled;
} g_foot;

/* deepseek-flash list price, USD per 1M tokens (api-docs.deepseek.com):
   cache hit 0.003, cache miss 0.15, output 0.6 off-peak; peak doubles.
   Peak = 01:00-04:00 and 06:00-10:00 UTC, Mon-Fri. */
static int utc_peak(void) {
  time_t t = time(NULL);
  struct tm tm;
  gmtime_r(&t, &tm);
  if (tm.tm_wday == 0 || tm.tm_wday == 6) return 0;
  return (tm.tm_hour >= 1 && tm.tm_hour < 4) || (tm.tm_hour >= 6 && tm.tm_hour < 10);
}

static void foot_add_usage(Stream *st) {
  g_foot.in += st->ptok;
  g_foot.out += st->ctok;
  g_foot.reason += st->rtok;
  g_foot.cached += st->cached;
  g_foot.ctx = st->ptok;
  double k = utc_peak() ? 2.0 : 1.0;
  double miss = (double)(st->ptok - st->cached);
  g_foot.cost += k * (miss * 0.15 + (double)st->cached * 0.003 +
                      (double)st->ctok * 0.6) / 1e6;
}

/* A live tool run returns 1 if the user pressed ESC. */
static int run_tool_turn(Msg *m) {
  /* push_msg may realloc g_msg: take the tool list before pushing anything */
  ToolCall *tcs = m->tcs;
  int ntc = m->ntc;
  static int seq;
  int interrupted = 0;

  for (int k = 0; k < ntc; k++) {
    ToolCall *t = &tcs[k];
    buf decoded = {0};
    if (t->args.n) jdec(&decoded, t->args.p, t->args.n);

    buf result = {0};
    BashArgs a;
    if (interrupted || g_cancel) {
      interrupted = 1;
      buf_adds(&result, "[skipped: interrupted by user]\n");
    } else if (!decoded.p || !parse_bash_args(decoded.p, &a)) {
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
      if (run_bash(a.command, a.async_ms, logpath, &result)) interrupted = 1;
      free(a.command);
      free(a.description);
    }

    Msg *tm = push_msg("tool");
    tm->tool_call_id = t->id ? xstrdup(t->id) : xstrdup("");
    tm->content = result.p ? result.p : xstrdup("(no output)\n");
    buf_free(&decoded);
  }
  return interrupted;
}

/* Run one user turn to completion. 0 ok, -1 error, -2 interrupted by ESC. */
static int agent_turn(TurnStats *ts) {
  ts->t0 = now_s();

  for (int iter = 0; iter < MAX_ITER; iter++) {
    Stream st;
    memset(&st, 0, sizeof st);
    st.t0 = now_s();

    int rc = stream_request(&st);
    ts->reqs++;
    foot_add_usage(&st);
    if (st.t_first && st.t_last > st.t_first) ts->gen += st.t_last - st.t_first;
    ts->ptok += st.ptok;
    ts->ctok += st.ctok;
    ts->rtok += st.rtok;
    ts->cached += st.cached;
    if (!ts->ttft && st.t_first) ts->ttft = st.t_first - st.t0;
    if (st.need_nl) {
      fputc('\n', stderr);
      st.need_nl = 0;
    }

    if (rc == -2) {
      /* keep what the model had said, unless a tool call was in flight */
      if (st.ntc == 0 && st.content.n) {
        if (st.content.p[st.content.n - 1] != '\n') buf_addc(&st.content, '\n');
        buf_adds(&st.content, "[interrupted by user]");
        Msg *m = push_msg("assistant");
        m->content = st.content.p;
        st.content = (buf){0};
      }
      ewf(C_ERR, "\n[esc: interrupted]\n");
      stream_free(&st);
      ts->elapsed = now_s() - ts->t0;
      return -2;
    }
    if (rc != 0) {
      stream_free(&st);
      ts->elapsed = now_s() - ts->t0;
      return -1;
    }

    Msg *m = push_msg("assistant");
    int ntc = st.ntc;
    ToolCall *tcs = NULL;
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

    if (st.finish_reason[0] && strcmp(st.finish_reason, "stop") &&
        strcmp(st.finish_reason, "tool_calls"))
      ewf(C_ERR, "[finish_reason %s]\n", st.finish_reason);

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
      ts->elapsed = now_s() - ts->t0;
      return 0;
    }

    ts->calls += ntc;
    int interrupted = run_tool_turn(m);
    stream_free(&st);
    if (interrupted) {
      ewf(C_ERR, "[esc: interrupted]\n");
      ts->elapsed = now_s() - ts->t0;
      return -2;
    }
  }
  ewf(C_ERR, "[stopped: %d tool iterations]\n", MAX_ITER);
  ts->elapsed = now_s() - ts->t0;
  return -1;
}

/* ---------------------------------------------------------------- status bar */

static int utf8_locale(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *cs = nl_langinfo(CODESET);
    cached = cs && (!strcmp(cs, "UTF-8") || !strcasecmp(cs, "utf8"));
  }
  return cached;
}

/* Screen columns in s[0..n): every byte that is not a UTF-8 continuation. */
static size_t disp_cols(const char *s, size_t n) {
  size_t cols = 0;
  for (size_t i = 0; i < n; i++)
    if (((unsigned char)s[i] & 0xC0) != 0x80) cols++;
  return cols;
}

/* Bytes of s covering at most maxcols screen columns (UTF-8 continuation
   bytes are never counted). Returns a byte offset, not a column count. */
static size_t take_cols(const char *s, size_t n, size_t maxcols) {
  size_t cols = 0, i = 0;
  while (i < n) {
    if (((unsigned char)s[i] & 0xC0) != 0x80) {
      if (cols == maxcols) break;
      cols++;
    }
    i++;
  }
  return i;
}

/* ---------------------------------------------------------------- footer */

static void tok_str(buf *b, long n) {
  if (n >= 1000000) {
    double v = (double)n / 1e6;
    buf_addf(b, v >= 10 ? "%.0fM" : "%.1fM", v);
  } else if (n >= 1000) {
    double v = (double)n / 1e3;
    buf_addf(b, v >= 10 ? "%.0fk" : "%.1fk", v);
  } else {
    buf_addf(b, "%ld", n);
  }
}

static int term_width(void) {
  int width = g_tty ? 80 : 100;
  struct winsize ws;
  if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 40) width = (int)ws.ws_col;
  return width;
}

/* cwd with $HOME written as ~; a long path loses its head, not its tail */
static void cwd_str(buf *b, size_t maxcols) {
  static char cwd[4096];
  static int got;
  if (!got) {
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "?");
    got = 1;
  }
  buf p = {0};
  const char *home = getenv("HOME");
  size_t hl = home ? strlen(home) : 0;
  if (home && !strncmp(cwd, home, hl)) {
    buf_adds(&p, "~");
    buf_adds(&p, cwd + hl);
  } else {
    buf_adds(&p, cwd);
  }

  size_t cols = disp_cols(p.p, p.n);
  if (cols > maxcols && maxcols) {
    size_t skip = take_cols(p.p, p.n, cols - (maxcols - 1));
    buf_adds(b, utf8_locale() ? "\xe2\x80\xa6" : "~");
    buf_add(b, p.p + skip, p.n - skip);
  } else {
    buf_adds(b, p.p ? p.p : "");
  }
  buf_free(&p);
}

/* Clear to end of line; keeps stale text from showing through a shorter line. */
static void eol(buf *b) {
  if (g_ui) buf_adds(b, "\033[K");
}

static void footer_text(buf *b) {
  /* line 1: working directory */
  cwd_str(b, (size_t)term_width() - 1);
  eol(b);
  buf_addc(b, '\n');

  /* line 2: tokens, cache, cost, context, mode, model, state */
  buf_adds(b, "\xe2\x86\x91");
  tok_str(b, g_foot.in);
  buf_adds(b, " \xe2\x86\x93");
  tok_str(b, g_foot.out);
  buf_adds(b, " R");
  tok_str(b, g_foot.cached);
  buf_adds(b, " CH");
  if (g_foot.in) buf_addf(b, "%.1f%%", 100.0 * (double)g_foot.cached / (double)g_foot.in);
  else buf_adds(b, "0%");
  if (g_foot.cost < 0.01) buf_addf(b, " $%.4f", g_foot.cost);
  else buf_addf(b, " $%.3f", g_foot.cost);
  buf_addf(b, " %.1f%%/1.0M", 100.0 * (double)g_foot.ctx / 1048576.0);
  buf_adds(b, " (auto)  " MODEL " ");
  if (g_foot.cancelled) {
    buf_adds(b, C_ERR);
    buf_adds(b, "\xe2\x80\xa2");
    buf_adds(b, C_DIM);
  } else {
    buf_adds(b, "\xe2\x80\xa2");
  }
  eol(b);
  buf_addc(b, '\n');

  /* line 3: last turn's speed */
  if (g_foot.ttft > 0) {
    buf_addf(b, "TTFT %.2fs \xc2\xb7 %.1f tok/s", g_foot.ttft, g_foot.tok_s);
  } else {
    buf_adds(b, "TTFT \xe2\x80\x94 \xc2\xb7 \xe2\x80\x94 tok/s");
  }
  buf_addf(b, " (%ld tok)", g_foot.turn_out);
  if (g_foot.cancelled) buf_adds(b, " \xc2\xb7 cancelled");
  eol(b);
}

/* Footer as three plain lines, for one-shot use and piped stdin. */
static void footer_put(void) {
  buf b = {0};
  buf_adds(&b, C_DIM);
  footer_text(&b);
  buf_adds(&b, C_RST);
  buf_addc(&b, '\n');
  fwrite(b.p, 1, b.n, stderr);
  fflush(stderr);
  buf_free(&b);
}

/* Prompt on the current row with the three footer lines under it, each
   written front to back in a single write() so the prompt appears only once
   the footer exists: anything typed after that lands on the prompt line. */
static void draw_prompt(void) {
  buf b = {0};
  buf_adds(&b, "\r\033[K");   /* wipe the row the prompt goes on */
  buf_addc(&b, '\n');
  buf_adds(&b, C_DIM);
  footer_text(&b);
  buf_adds(&b, C_RST);
  buf_adds(&b, "\r\033[3A");  /* three lines up: the prompt row */
  buf_adds(&b, C_USER);
  buf_adds(&b, "> ");
  buf_adds(&b, C_RST);
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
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
  g_multi = curl_multi_init();
  if (!g_multi) die("curl_multi_init failed");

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
  setlocale(LC_CTYPE, "");
  g_tty = isatty(2);
  g_ui = isatty(0) && isatty(1) && isatty(2);
  atexit(tty_restore);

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
  TurnStats ts;
  memset(&ts, 0, sizeof ts);

  if (one_shot) {
    ewf(C_DIM, "[%s via %s | tool: bash]\n", MODEL, base);
    Msg *m = push_msg("user");
    m->content = prompt.p;
    prompt = (buf){0};
    g_cancel = 0;
    tty_cbreak();
    rc = agent_turn(&ts);
    tty_cooked();
    g_foot.ttft = ts.ttft;
    g_foot.turn_out = ts.ctok;
    g_foot.tok_s = ts.gen > 0 ? (double)ts.ctok / ts.gen : 0.0;
    g_foot.cancelled = rc == -2;
    footer_put();
    rc = rc ? 1 : 0;
  } else {
    char *line = NULL;
    size_t cap = 0;
    for (;;) {
      if (g_ui) draw_prompt();
      else if (isatty(0)) {
        fprintf(stdout, "%s> %s", C_USER, C_RST);
        fflush(stdout);
      }

      ssize_t r = getline(&line, &cap, stdin);
      if (g_ui) { /* the cursor dropped onto the footer: erase it all */
        fputs("\r\033[J", stdout);
        fflush(stdout);
      }
      if (r <= 0) break;
      while (r && (line[r - 1] == '\n' || line[r - 1] == '\r')) line[--r] = 0;
      /* an ESC pressed while idle lands in the input buffer: drop it */
      {
        size_t w = 0;
        for (size_t i = 0; i < (size_t)r; i++)
          if (line[i] != '\x1b') line[w++] = line[i];
        line[w] = 0;
        r = (ssize_t)w;
      }
      if (!r) continue;
      if (!strcmp(line, "/exit") || !strcmp(line, "/quit") || !strcmp(line, "exit"))
        break;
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
        memset(&ts, 0, sizeof ts);
        memset(&g_foot, 0, sizeof g_foot);
        ewf(C_DIM, "[history cleared]\n");
        continue;
      }

      Msg *m = push_msg("user");
      m->content = xstrdup(line);
      memset(&ts, 0, sizeof ts);
      g_cancel = 0;
      tty_cbreak();
      int tres = agent_turn(&ts);
      tty_cooked();
      g_foot.ttft = ts.ttft;
      g_foot.turn_out = ts.ctok;
      g_foot.tok_s = ts.gen > 0 ? (double)ts.ctok / ts.gen : 0.0;
      g_foot.cancelled = tres == -2;
      if (!g_ui) footer_put();
    }
    free(line);
  }

  curl_easy_cleanup(g_curl);
  curl_global_cleanup();
  return rc ? 1 : 0;
}
