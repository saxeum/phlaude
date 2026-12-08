/* chat.c -- minimal, fast CLI chat agent.
 *
 * One model (deepseek/deepseek-v4.1-flash on OpenRouter), one tool (bash),
 * no permission checks.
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
#include <stdint.h>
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

#define MODEL_ID "deepseek/deepseek-v4.1-flash" /* OpenRouter id */
#define MODEL_NAME "deepseek-v4.1-flash"        /* shown in the footer */
#define DEFAULT_BASE "https://openrouter.ai/api/v1"
#define KEY_NAME "OPENROUTER_API_KEY"
#define MAX_TOOL_CALLS 16
#define MAX_ITER 64
#define HEAD_LINES 400
#define TAIL_LINES 400
#define MAX_PART (200 * 1024)  /* bytes per head/tail segment */
#define MAX_RESULT (64 * 1024) /* bytes of tool output kept in one message */
#define HIST_TOOL_BUDGET (256 * 1024) /* bytes of tool output kept in history */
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
  if (need > SIZE_MAX / 2) die("string too large"); /* keeps the sum below */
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

static void buf_copy(buf *dst, const buf *src) {
  if (src && src->n) buf_add(dst, src->p, src->n);
}

static void buf_addc(buf *b, char c) {
  buf_reserve(b, 1);
  b->p[b->n++] = c;
  b->p[b->n] = 0;
}

static void buf_addf(buf *b, const char *fmt, ...) {
  char tmp[512];
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if (n < 0) { va_end(ap2); return; }
  if ((size_t)n < sizeof tmp) {
    va_end(ap2);
    buf_add(b, tmp, (size_t)n);
    return;
  }
  buf_reserve(b, (size_t)n); /* grew the buffer: now it fits */
  vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap2);
  b->n += (size_t)n;
  va_end(ap2);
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

static double jdbl(const char *j, const char *pat, double dflt) {
  const char *p = strstr(j, pat);
  if (!p) return dflt;
  return strtod(p + strlen(pat), NULL);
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
/* Thinking gets a register nothing else uses: grey italic, indented. Dim on
   its own would collide with the harness's own meta lines (footer, timings). */
#define C_THINK (g_tty ? "\033[2m\033[3m\033[38;5;244m" : "")
#define C_THINK_H (g_tty ? "\033[2m\033[38;5;246m" : "")

/* Terminal width in columns; the footer and the thinking block both wrap
   against it. 80/100 are only fallbacks for a pipe. */
static int term_width(void) {
  int width = g_tty ? 80 : 100;
  struct winsize ws;
  if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 40) width = (int)ws.ws_col;
  return width;
}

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

/* Non-canonical, no echo: a lone ESC reaches us without a newline. The
   SIGINT handler goes in either way, so ^C stops the turn instead of the
   process when stdin is a pipe. */
static void tty_cbreak(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_sigint;
  sigaction(SIGINT, &sa, NULL);

  if (g_cbreak || !isatty(0)) return;
  if (tcgetattr(0, &g_tio) < 0) return;
  struct termios t = g_tio;
  t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
  t.c_cc[VMIN] = 1;
  t.c_cc[VTIME] = 0;
  if (tcsetattr(0, TCSAFLUSH, &t) == 0) g_cbreak = 1;
}

static void tty_cooked(void) {
  tty_restore();
  signal(SIGINT, SIG_DFL);
}

/* Consume one pending key, if any. ESC sets *esc. Returns 1 if consumed.
   During a turn the keyboard is a single control: typeahead is discarded, so
   a stray key cannot leak into the next prompt. */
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
  double cost;
  int have_usage;
  int have_content, have_reasoning, need_nl, overflow, thinking_open;
  int tcol, tindent; /* thinking: current column, and "indent not yet written" */
  buf tword;         /* thinking: the word being collected for wrapping */
  double t0, t_first, t_last;
  int done;
} Stream;

static void stream_free(Stream *st) {
  buf_free(&st->content);
  buf_free(&st->reasoning);
  buf_free(&st->line);
  buf_free(&st->raw);
  buf_free(&st->tword);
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

/* Thinking is displayed at a two-column hanging indent, wrapped to the
   terminal ourselves: the terminal's own wrap would put continuation lines
   back at column 0 and the block would lose its edge. */
static void think_indent(Stream *st) {
  if (!st->tindent) return;
  fputs("  ", stderr);
  st->tcol = 2;
  st->tindent = 0;
}

static void think_word(Stream *st, int width) {
  if (!st->tword.n) return;
  int room = width - 2;
  if (room < 20) room = 20;
  if (st->tcol > 2 && st->tcol + (int)st->tword.n > room) {
    fputc('\n', stderr);
    st->tindent = 1;
    st->tcol = 0;
  }
  think_indent(st);
  fwrite(st->tword.p, 1, st->tword.n, stderr);
  st->tcol += (int)st->tword.n;
  st->tword.n = 0;
}

static void think_put(Stream *st, const char *s, size_t n) {
  int width = term_width();
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (c == '\n') {
      think_word(st, width);
      fputc('\n', stderr);
      st->tindent = 1; /* indent written when the line has something on it */
      st->tcol = 0;
    } else if (c == ' ' || c == '\t') {
      think_word(st, width);
      if (!st->tindent && st->tcol < width - 1) {
        fputc(' ', stderr);
        st->tcol++;
      }
    } else {
      if (st->tword.n > 4096) think_word(st, width); /* unbroken token */
      buf_addc(&st->tword, c);
    }
  }
}

/* End the thinking block: finish the line and put the terminal's colour back,
   so grey italic cannot leak into the answer or the tool's own output. */
static void thinking_close(Stream *st) {
  if (!st->thinking_open) return;
  think_word(st, term_width());
  fputc('\n', stderr);
  fputs(C_RST, stderr);
  fflush(stderr);
  st->thinking_open = 0;
  st->need_nl = 0;
}

static void show_reasoning(Stream *st, const char *v, size_t n) {
  if (g_quiet_reasoning) return;
  if (!st->have_reasoning) {
    st->have_reasoning = 1;
    fputs(C_THINK_H, stderr);
    fputs("  thinking", stderr);
    fputs(C_RST, stderr);
    fputc('\n', stderr);
    fputs(C_THINK, stderr);
    st->thinking_open = 1;
    st->tindent = 1;
  }
  size_t prev = st->reasoning.n;
  jdec(&st->reasoning, v, n);
  think_put(st, st->reasoning.p + prev, st->reasoning.n - prev);
  fflush(stderr);
  st->need_nl = 1;
}

static void handle_chunk(Stream *st, const char *j) {
  const char *v;
  size_t n;
  st->t_last = now_s();

  /* DeepSeek's own field is reasoning_content; OpenRouter normalises the same
     stream to "reasoning". */
  if (jfield(j, "\"reasoning_content\":", &v, &n) ||
      jfield(j, "\"reasoning\":", &v, &n))
    show_reasoning(st, v, n);

  if (jfield(j, "\"content\":", &v, &n)) {
    size_t prev = st->content.n;
    jdec(&st->content, v, n);
    if (st->content.n > prev) {
      if (!st->have_content) {
        st->have_content = 1;
        thinking_close(st);
      }
      fwrite(st->content.p + prev, 1, st->content.n - prev, stdout);
      fflush(stdout);
    }
  }

  /* A single delta may carry several calls: walk every "index" and read
     id/name/arguments out of that call's own slice of the delta. */
  const char *tc = strstr(j, "\"tool_calls\":");
  if (tc) {
    const char *end = j + strlen(j);
    const char *ip = strstr(tc, "\"index\":");
    for (;;) {
      int idx = 0;
      const char *seg_end;
      if (ip) {
        idx = (int)strtol(ip + 8, NULL, 10);
        const char *next = strstr(ip + 8, "\"index\":");
        seg_end = next ? next : end;
      } else {
        seg_end = end; /* no index at all: the whole delta is one call */
      }

      if (idx < 0) idx = 0;
      if (idx >= MAX_TOOL_CALLS) {
        st->overflow = 1;
        return;
      }
      while (st->ntc <= idx) memset(&st->tc[st->ntc++], 0, sizeof(ToolCall));
      ToolCall *t = &st->tc[idx];

      char *seg = strndup(ip ? ip : tc, (size_t)(seg_end - (ip ? ip : tc)));
      if (!seg) die("out of memory");
      if (!t->id && jfield(seg, "\"id\":", &v, &n)) {
        buf b = {0};
        jdec(&b, v, n);
        t->id = b.p ? b.p : xstrdup("");
      }
      if (!t->name && jfield(seg, "\"name\":", &v, &n)) {
        buf b = {0};
        jdec(&b, v, n);
        t->name = b.p ? b.p : xstrdup("");
      }
      if (jfield(seg, "\"arguments\":", &v, &n)) buf_add(&t->args, v, n);
      free(seg);

      if (!ip || !strstr(ip + 8, "\"index\":")) break;
      ip = strstr(ip + 8, "\"index\":");
    }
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
    st->cost = jdbl(u, "\"cost\":", st->cost);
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

static void trim_history(void) {
  size_t total = 0;
  for (int i = 0; i < g_nmsg; i++)
    if (!strcmp(g_msg[i].role, "tool") && g_msg[i].content)
      total += strlen(g_msg[i].content);
  if (total <= HIST_TOOL_BUDGET) return;

  /* Oldest first, keeping the two most recent results intact. */
  for (int i = 0; i < g_nmsg && total > HIST_TOOL_BUDGET; i++) {
    if (strcmp(g_msg[i].role, "tool") || !g_msg[i].content) continue;
    if (i >= g_nmsg - 2) continue;
    size_t n = strlen(g_msg[i].content);
    total -= n;
    free(g_msg[i].content);
    g_msg[i].content = xstrdup("[earlier output elided to keep the context small]");
    total += strlen(g_msg[i].content);
  }
}

static int stream_request(Stream *st) {
  trim_history();
  g_body.n = 0;
  if (g_body.p) g_body.p[0] = 0;

  buf_adds(&g_body, "{\"model\":\"" MODEL_ID "\",\"stream\":true,"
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
    /* reasoning_content is never sent back: the API rejects it in input,
       and where it is accepted it doubles the input token count. */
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
  {
    const char *errm = "\"error\":";
    if (st->raw.p && strstr(st->raw.p, errm)) {
      /* an error body, whether or not the status said so */
      if (http == 200) ewf(C_ERR, "[http 200 with error]\n");
      if (st->raw.n) fprintf(stderr, "%s\n", st->raw.p);
      return -1;
    }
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

/* Commands left running past their deadline. Their status is collected
   rather than discarded, so a background job that exits is reported. */
typedef struct {
  pid_t pid;
  char *log;
} BgJob;

static BgJob g_bg[64];
static int g_nbg;

static void remember_background(pid_t pid, const char *log) {
  if (g_nbg == (int)(sizeof g_bg / sizeof g_bg[0])) {
    /* full: drop the oldest, which stays findable through its log path */
    free(g_bg[0].log);
    memmove(g_bg, g_bg + 1, sizeof(BgJob) * (size_t)(g_nbg - 1));
    g_nbg--;
  }
  g_bg[g_nbg].pid = pid;
  g_bg[g_nbg].log = xstrdup(log);
  g_nbg++;
}

/* Collect any finished background job; report it on stderr. */
static void reap_background(void) {
  for (int i = 0; i < g_nbg; i++) {
    int status = 0;
    pid_t r = waitpid(g_bg[i].pid, &status, WNOHANG);
    if (r == 0) continue; /* still running */
    if (r == g_bg[i].pid) {
      int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
      ewf(C_DIM, "[background %d finished, exit %d | log %s]\n", (int)g_bg[i].pid,
          code, g_bg[i].log);
    }
    free(g_bg[i].log);
    memmove(g_bg + i, g_bg + i + 1, sizeof(BgJob) * (size_t)(g_nbg - i - 1));
    g_nbg--;
    i--;
  }
}

/* Cap one tool result: head and tail kept, middle elided. */
static void cap_result(buf *out) {
  if (out->n <= MAX_RESULT) return;
  buf t = {0};
  size_t head = MAX_RESULT / 2, tail = MAX_RESULT / 2;
  buf_add(&t, out->p, head);
  buf_addf(&t, "\n[%zu bytes omitted from this result; read the log file]\n",
           out->n - head - tail);
  buf_add(&t, out->p + out->n - tail, tail);
  buf_free(out);
  *out = t;
}

/* Copy [from,to) of a log into out. Returns 1 if the part was cut short. */
static int emit_range(int fd, off_t from, off_t to, buf *out) {
  if (to <= from) return 0;
  if (lseek(fd, from, SEEK_SET) < 0) return 0;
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
      return 1;
    }
    buf_add(out, b, keep);
    written += keep;
    left -= r;
  }
  return 0;
}

/* Offset just past the HEAD_LINES-th newline: one short forward read. */
static off_t head_end_of(int fd, off_t size) {
  if (lseek(fd, 0, SEEK_SET) < 0) return size;
  char b[65536];
  long seen = 0;
  off_t pos = 0;
  ssize_t r;
  while ((r = read(fd, b, sizeof b)) > 0) {
    for (ssize_t i = 0; i < r; i++) {
      if (b[i] != '\n') continue;
      if (++seen == HEAD_LINES) return pos + i + 1;
    }
    pos += r;
  }
  return size;
}

/* Offset where the last TAIL_LINES lines begin: read backwards from EOF. */
static off_t tail_start_of(int fd, off_t size) {
  char b[32768];
  long seen = 0;
  off_t end = size;
  while (end > 0) {
    off_t from = end > (off_t)sizeof b ? end - sizeof b : 0;
    size_t want = (size_t)(end - from);
    if (pread(fd, b, want, from) != (ssize_t)want) return 0;
    for (size_t i = want; i-- > 0;) {
      if (b[i] != '\n') continue;
      if (++seen > TAIL_LINES) return from + (off_t)i + 1;
    }
    end = from;
  }
  return 0;
}

/* First HEAD_LINES and last TAIL_LINES lines of the log, in out. total is the
   line count taken while the output was drained, so this never re-reads the
   whole file. Returns the line count. */
static long log_summary(int fd, const char *path, buf *out, long nl) {
  struct stat sb;
  if (fstat(fd, &sb) != 0) return 0;
  off_t size = sb.st_size;
  if (size <= 0) return 0;

  long total = nl;
  char last;
  if (pread(fd, &last, 1, size - 1) == 1 && last != '\n') total++; /* partial last line */
  if (total <= 0) return 0;

  if (total <= HEAD_LINES + TAIL_LINES) {
    if (emit_range(fd, 0, size, out)) buf_adds(out, "\n[truncated; read the log file]\n");
    if (out->n && out->p[out->n - 1] != '\n') buf_addc(out, '\n');
    return total;
  }

  off_t head_end = head_end_of(fd, size);
  off_t tail_start = tail_start_of(fd, size);
  if (emit_range(fd, 0, head_end, out)) buf_adds(out, "[truncated]\n");
  if (out->n && out->p[out->n - 1] != '\n') buf_addc(out, '\n');
  buf_addf(out, "[... %ld lines omitted; full log: %s]\n",
           total - HEAD_LINES - TAIL_LINES, path);
  if (emit_range(fd, tail_start, size, out)) buf_adds(out, "[truncated]\n");
  if (out->n && out->p[out->n - 1] != '\n') buf_addc(out, '\n');
  return total;
}

/* Live echo of command output. Escape sequences are dropped: a file that
   prints one should not be able to retitle the terminal or write to the
   clipboard (OSC 52). The log keeps the raw bytes for the model. */
typedef struct {
  int state; /* 0 plain, 1 after ESC, 2 CSI, 3 OSC */
} EchoFilter;

static void echo_filtered(EchoFilter *f, const char *s, size_t n) {
  buf o = {0};
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    switch (f->state) {
      case 1: /* ESC seen */
        if (c == '[') f->state = 2;
        else if (c == ']') f->state = 3;
        else f->state = 0;
        continue;
      case 2: /* CSI: ends at a byte in @..~ */
        if (c >= '@' && c <= '~') f->state = 0;
        continue;
      case 3: /* OSC: ends at BEL or ESC \ */
        if (c == 0x07) f->state = 0;
        else if (c == 0x1b) f->state = 4;
        continue;
      case 4: /* inside OSC, saw ESC: BEL-terminated or ST */
        f->state = (c == '\\') ? 0 : 3;
        continue;
      default:
        break;
    }
    if (c == 0x1b) {
      f->state = 1;
      continue;
    }
    if (c == '\n' || c == '\t' || c == '\r' || (c >= 0x20 && c != 0x7f)) {
      buf_addc(&o, (char)c);
    }
  }
  if (o.n) (void)!write(1, o.p, o.n);
  buf_free(&o);
}

/* Copy new log bytes to stdout, counting newlines on the way. */
static void drain_to(int fd, char *b, size_t bn, long *nl, EchoFilter *ef) {
  if (fd < 0) return;
  ssize_t r;
  while ((r = read(fd, b, bn)) > 0) {
    for (ssize_t i = 0; i < r; i++)
      if (b[i] == '\n') (*nl)++;
    echo_filtered(ef, b, (size_t)r);
  }
}

/* Run cmd; echo its output live, collect head/tail into out. */
static int run_bash(const char *cmd, long async_ms, const char *logpath, buf *out) {
  int logfd = open(logpath, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC | O_LARGEFILE,
                   0600);
  if (logfd < 0) {
    buf_addf(out, "[chat: cannot create log %s: %s]\n", logpath, strerror(errno));
    return 0;
  }
  reap_background();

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
  setpgid(pid, pid); /* also here: ESC can arrive before the child runs */

  int fd = open(logpath, O_RDONLY | O_CLOEXEC | O_LARGEFILE);
  char b[65536];
  EchoFilter ef = {0};
  int status = 0, alive = 1, interrupted = 0;
  long nl = 0;
  double deadline = async_ms > 0 ? t0 + (double)async_ms / 1000.0 : 0.0;

  for (;;) {
    drain_to(fd, b, sizeof b, &nl, &ef);
    int esc = 0;
    if (key_poll(0, &esc) && esc) g_cancel = 1;
    if (g_cancel) {
      interrupted = 1;
      break;
    }
    if (waitpid(pid, &status, WNOHANG) == pid) {
      drain_to(fd, b, sizeof b, &nl, &ef);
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
    if (kill(-pid, SIGTERM) != 0) kill(pid, SIGTERM);
    int done = 0;
    for (int i = 0; i < 100 && !done; i++) {
      if (waitpid(pid, &status, WNOHANG) == pid) done = 1;
      else {
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
      }
    }
    if (!done) {
      if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    drain_to(fd, b, sizeof b, &nl, &ef);
    buf_addf(out, "[interrupted by user after %ldms: killed process group %d]\n",
             ms, (int)pid);
    if (fd >= 0) log_summary(fd, logpath, out, nl);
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
    if (fd >= 0) log_summary(fd, logpath, out, nl);
    remember_background(pid, logpath);
    ewf(C_DIM, "[still running: pid %d | log %s]\n", (int)pid, logpath);
  } else {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    long lines = fd >= 0 ? log_summary(fd, logpath, out, nl) : 0;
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
  double cost; /* USD, as reported by the API's usage.cost */
  double ttft, tok_s;
  long turn_out;
  int cancelled;
} g_foot;

static void foot_add_usage(Stream *st) {
  g_foot.in += st->ptok;
  g_foot.out += st->ctok;
  g_foot.reason += st->rtok;
  g_foot.cached += st->cached;
  g_foot.ctx = st->ptok;
  g_foot.cost += st->cost; /* OpenRouter bills across many providers; it
                              reports what the request actually cost */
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

    if (!result.p) buf_adds(&result, "(no output)\n");
    cap_result(&result);
    Msg *tm = push_msg("tool");
    tm->tool_call_id = t->id ? xstrdup(t->id) : xstrdup("");
    tm->content = result.p;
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
    if (st.need_nl) st.need_nl = 0;
    thinking_close(&st);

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
    if (st.overflow) {
      ewf(C_ERR, "[too many tool calls in one response (max %d)]\n", MAX_TOOL_CALLS);
      stream_free(&st);
      ts->elapsed = now_s() - ts->t0;
      return -1;
    }
    if (st.ntc == 0 && (!st.content.p || !*st.content.p)) {
      /* Nothing to show and nothing to call: pushing this would put a
         contentless assistant message in the history for the next request. */
      ewf(C_ERR, "[empty response]\n");
      if (st.raw.n) fprintf(stderr, "%s\n", st.raw.p);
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
  buf_adds(b, " (auto)  " MODEL_NAME " ");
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
  if (g_foot.ttft > 0) buf_addf(b, "TTFT %.2fs", g_foot.ttft);
  else buf_adds(b, "TTFT \xe2\x80\x94");
  buf_adds(b, " \xc2\xb7 ");
  if (g_foot.tok_s > 0) buf_addf(b, "%.1f tok/s", g_foot.tok_s);
  else buf_adds(b, "\xe2\x80\x94 tok/s");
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

/* Drop escape sequences and control bytes from a line of input: an arrow key
   echoed by the terminal must never become part of a user message. */
static void sanitize_line(char *s) {
  size_t w = 0;
  int state = 0; /* 0 plain, 1 after ESC, 2 CSI, 3 OSC, 4 OSC+ESC */
  for (size_t i = 0; s[i]; i++) {
    unsigned char c = (unsigned char)s[i];
    switch (state) {
      case 1:
        state = (c == '[') ? 2 : (c == ']') ? 3 : 0;
        continue;
      case 2:
        if (c >= '@' && c <= '~') state = 0;
        continue;
      case 3:
        state = (c == 0x07) ? 0 : (c == 0x1b) ? 4 : 3;
        continue;
      case 4:
        state = (c == '\\') ? 0 : 3;
        continue;
      default:
        break;
    }
    if (c == 0x1b) { state = 1; continue; }
    if (c == '\t' || c >= 0x20) s[w++] = (char)c;
  }
  s[w] = 0;
}

/* Wipe the rows the prompt occupied and reprint the cleaned line, so the
   footer never lingers and escape junk never reaches the transcript. Text is
   NULL when the line was empty: just clear and let the next prompt be drawn.
   The cursor sits one row below the prompt by now (the tty echoed the
   newline), plus whatever rows the typed line wrapped to. */
static void prompt_done(const char *text) {
  int width = term_width();
  size_t cols = 2 + (text ? disp_cols(text, strlen(text)) : 0);
  int rows = width > 0 ? (int)(cols / (size_t)width) : 0;
  buf b = {0};
  buf_addc(&b, '\r');
  buf_addf(&b, "\033[%dA", rows + 1);
  buf_adds(&b, "\033[J");
  if (text) {
    buf_adds(&b, C_USER);
    buf_adds(&b, "> ");
    buf_adds(&b, C_RST);
    buf_adds(&b, text);
    buf_addc(&b, '\n');
  }
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

/* ------------------------------------------------------------ prompt editor */

/* Earlier queries, newest last. In memory for the session only. */
static char **g_hist;
static int g_nhist, g_cap_hist;

static void hist_push(const char *s) {
  if (!s || !*s) return;
  if (g_nhist && !strcmp(g_hist[g_nhist - 1], s)) return; /* no repeats */
  if (g_nhist == g_cap_hist) {
    g_cap_hist = g_cap_hist ? g_cap_hist * 2 : 32;
    g_hist = realloc(g_hist, (size_t)g_cap_hist * sizeof *g_hist);
    if (!g_hist) die("out of memory");
  }
  g_hist[g_nhist++] = xstrdup(s);
}

/* Drop the last character (all its UTF-8 bytes) from b. */
static void drop_last_char(buf *b) {
  if (!b->n) return;
  size_t n = b->n - 1;
  while (n > 0 && ((unsigned char)b->p[n] & 0xC0) == 0x80) n--;
  b->n = n;
  if (b->p) b->p[n] = 0;
}

/* Rewind onto the prompt row, clear it and everything under it (the footer),
   then redraw both with text on the prompt line. Used while editing. */
static void prompt_redraw(const char *text) {
  int width = term_width();
  size_t cols = 2 + disp_cols(text, strlen(text));
  int rows = width > 0 ? (int)(cols / (size_t)width) : 0;
  buf b = {0};
  buf_addc(&b, '\r');
  if (rows > 0) buf_addf(&b, "\033[%dA", rows);
  buf_adds(&b, "\033[J");
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
  draw_prompt();
  if (*text) (void)!write(1, text, strlen(text));
}

/* Read one line on a terminal: type, backspace, ^U, ^D, and Up/Down to walk
   the queries already sent. Nothing is left for the tty to echo, which is
   also why arrow keys can no longer inject junk into a message. */
static ssize_t read_line_ui(char **out, size_t *cap) {
  buf b = {0};
  buf draft = {0}; /* what was being typed before the first Up */
  int hist = -1;   /* -1: the line being typed; else an index into g_hist */

  tty_cbreak();
  for (;;) {
    unsigned char c;
    if (read(0, &c, 1) != 1) {
      tty_cooked();
      buf_free(&b);
      buf_free(&draft);
      return -1;
    }

    if (c == '\n' || c == '\r') {
      fputc('\n', stdout); /* prompt_done() expects the echoed newline */
      fflush(stdout);
      break;
    }
    if (c == 0x04) { /* ^D */
      if (!b.n) {
        tty_cooked();
        buf_free(&b);
        buf_free(&draft);
        return -1;
      }
      continue;
    }
    if (c == 0x7f || c == 0x08) {
      if (b.n) {
        drop_last_char(&b);
        fputs("\b \b", stdout);
        fflush(stdout);
      }
      continue;
    }
    if (c == 0x15) { /* ^U */
      b.n = 0;
      prompt_redraw("");
      continue;
    }
    if (c == 0x1b) { /* ESC, and the CSI sequences that begin with it */
      unsigned char s[2] = {0, 0};
      int got = 0;
      struct pollfd p = {0, POLLIN, 0};
      while (got < 2 && poll(&p, 1, 40) > 0 && read(0, &s[got], 1) == 1) got++;

      if (got == 2 && s[0] == '[' && (s[1] == 'A' || s[1] == 'B')) {
        int want_up = s[1] == 'A';
        if (want_up) {
          if (!g_nhist) continue;
          if (hist < 0) { /* keep the half-typed line for when we come back */
            buf_free(&draft);
            draft = (buf){0};
            buf_add(&draft, b.p ? b.p : "", b.n);
            hist = g_nhist - 1;
          } else if (hist > 0) {
            hist--;
          }
        } else {
          if (hist < 0) continue;
          hist++;
          if (hist >= g_nhist) hist = -1;
        }
        buf_free(&b);
        b = (buf){0};
        if (hist < 0) buf_copy(&b, &draft);
        else buf_adds(&b, g_hist[hist]);
        prompt_redraw(b.p ? b.p : "");
      } else if (got == 0) { /* a lone ESC clears the line */
        b.n = 0;
        prompt_redraw("");
      }
      continue;
    }
    if (c >= 0x20) { /* printable: keep and echo */
      buf_addc(&b, (char)c);
      fputc((char)c, stdout);
      fflush(stdout);
    }
  }

  tty_cooked();
  buf_free(&draft);
  if (*cap < b.n + 1) {
    free(*out);
    *out = malloc(b.n + 1);
    if (!*out) die("out of memory");
    *cap = b.n + 1;
  }
  memcpy(*out, b.p ? b.p : "", b.n + 1);
  ssize_t len = (ssize_t)b.n;
  buf_free(&b);
  return len;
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
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      fprintf(stdout,
              "usage: chat [-q] [prompt ...]\n"
              "\n"
              "  no arguments   interactive session (/reset, /exit)\n"
              "  prompt ...     one-shot: run the turn and exit\n"
              "  -q, --quiet    hide the model's reasoning\n"
              "\n"
              "ESC interrupts a turn and returns to the prompt.\n"
              "Model: " MODEL_NAME " via OpenRouter. Key: $" KEY_NAME
              " or ~/.env.\n"
              "Commands run unsandboxed as you; output goes to "
              "%s/<pid>-<n>.log (kept, never pruned).\n",
              log_dir());
      curl_global_cleanup();
      return 0;
    } else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) {
      quiet = 1;
    } else if (!strcmp(a, "--")) {
      for (i++; i < argc; i++) {
        if (prompt.n) buf_addc(&prompt, ' ');
        buf_adds(&prompt, argv[i]);
      }
      one_shot = prompt.n > 0;
      break;
    } else if (a[0] == '-' && a[1]) {
      die("unknown option %s (try --help)", a);
    } else {
      if (prompt.n) buf_addc(&prompt, ' ');
      buf_adds(&prompt, a);
      one_shot = 1;
    }
  }
  g_quiet_reasoning = quiet ? "" : NULL;

  const char *key = getenv(KEY_NAME);
  char *keybuf = NULL;
  if (!key || !*key) {
    const char *home = getenv("HOME");
    char path[4096];
    snprintf(path, sizeof path, "%s/.env", home ? home : ".");
    keybuf = env_file_get(path, KEY_NAME);
    if (!keybuf) die("%s not set and not found in %s", KEY_NAME, path);
    key = keybuf;
  }
  const char *base = getenv("OPENROUTER_API_BASE");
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
    ewf(C_DIM, "[%s via %s | tool: bash]\n", MODEL_ID, base);
    Msg *m = push_msg("user");
    m->content = prompt.p;
    prompt = (buf){0};
    g_cancel = 0;
    tty_cbreak();
    rc = agent_turn(&ts);
    tty_cooked();
    g_foot.ttft = ts.ttft;
    g_foot.turn_out = ts.ctok;
    g_foot.tok_s = ts.gen > 0.05 ? (double)ts.ctok / ts.gen : 0.0;
    g_foot.cancelled = rc == -2;
    footer_put();
    rc = rc == -2 ? 130 : (rc ? 1 : 0);
  } else {
    char *line = NULL;
    size_t cap = 0;
    for (;;) {
      reap_background();
      if (g_ui) draw_prompt();
      else if (isatty(0)) {
        fprintf(stdout, "%s> %s", C_USER, C_RST);
        fflush(stdout);
      }

      ssize_t r;
      if (g_ui) {
        r = read_line_ui(&line, &cap); /* already free of escape sequences */
      } else {
        r = getline(&line, &cap, stdin);
        if (r > 0) {
          while (r && (line[r - 1] == '\n' || line[r - 1] == '\r')) line[--r] = 0;
          sanitize_line(line);
          r = (ssize_t)strlen(line);
        }
      }
      if (r < 0) break;
      if (g_ui) prompt_done(r ? line : NULL);
      if (!r) continue;
      hist_push(line);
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
      g_foot.tok_s = ts.gen > 0.05 ? (double)ts.ctok / ts.gen : 0.0;
      g_foot.cancelled = tres == -2;
      if (tres == -1) rc = 1;
      if (!g_ui) footer_put();
    }
    free(line);
  }

  curl_easy_cleanup(g_curl);
  curl_global_cleanup();
  return rc; /* 0 ok, 1 error, 130 interrupted (one-shot) */
}
