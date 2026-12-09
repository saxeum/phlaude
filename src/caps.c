/* caps.c -- terminal capabilities from terminfo (the ncurses database).
   See caps.h for the policy. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <term.h>

#include "caps.h"

static int g_ready, g_has_csr, g_tried;

void caps_init(void) {
  if (g_tried) return;
  g_tried = 1;
  int err = 0;
  /* fd 2 is a terminal whenever the bar would be pinned; TERM carries the
     capability set. A failure just means no csr (and the VT100 fallbacks). */
  g_ready = setupterm(NULL, 2, &err) == 0;
  g_has_csr = g_ready && tigetstr("csr") != (char *)-1 && tigetstr("csr");
}

int caps_has_csr(void) { return g_has_csr; }

/* tputs() emits one character at a time and has no context argument, so the
   sink is module-global for the duration of one emit. tputs also strips the
   terminfo padding (`$<5>`) and applies it as a real delay, which writing the
   string raw would not do. */
static buf *g_sink;

static int put_cb(int c) {
  if (g_sink) buf_addc(g_sink, (char)c);
  return c;
}

/* tigetstr returns (char*)-1 when the capability is absent: that is the
   "do not use it" case ncurses honours. */
static char *capstr(const char *cap) {
  if (!g_ready) return NULL;
  char *t = tigetstr((char *)cap);
  return (t && t != (char *)-1) ? t : NULL;
}

/* Emit a terminfo string (padding processed); absent is a no-op. */
static void emit(buf *b, const char *cap) {
  char *t = capstr(cap);
  if (!t) return;
  g_sink = b;
  tputs(t, 1, put_cb);
  g_sink = NULL;
}

/* Emit a capability rendered with parameters; absent is a no-op. */
static void emitn(buf *b, const char *cap, long a, long c) {
  char *t = capstr(cap);
  if (!t) return;
  char *s = tparm(t, a, c);
  if (!s) return;
  g_sink = b;
  tputs(s, 1, put_cb);
  g_sink = NULL;
}

/* Emit the terminfo string, else the VT100 fallback. `csr` is the one
   capability with no fallback (caps_has_csr gates the whole bar). */
static void emit_or(buf *b, const char *cap, const char *fb) {
  if (capstr(cap)) emit(b, cap);
  else buf_adds(b, fb);
}

static void emitn_or(buf *b, const char *cap, long a, long c,
                     const char *fmt, long p1, long p2) {
  if (capstr(cap)) {
    emitn(b, cap, a, c);
  } else {
    buf_addf(b, fmt, p1, p2);
  }
}

void cap_csr(buf *b, int top, int bot) { emitn(b, "csr", top, bot); }
void cap_cup(buf *b, int row, int col) {
  emitn_or(b, "cup", (long)row, (long)col, "\033[%ld;%ldH",
           (long)row + 1, (long)col + 1);
}
void cap_cuu(buf *b, int n) {
  if (capstr("cuu")) emitn(b, "cuu", (long)n, 0);
  else buf_addf(b, "\033[%dA", n);
}
void cap_cub(buf *b, int n) {
  if (n <= 0) return;
  if (capstr("cub")) emitn(b, "cub", (long)n, 0);
  else buf_addf(b, "\033[%dD", n);
}
void cap_cuf(buf *b, int n) {
  if (n <= 0) return;
  if (capstr("cuf")) emitn(b, "cuf", (long)n, 0);
  else buf_addf(b, "\033[%dC", n);
}
void cap_el(buf *b) { emit_or(b, "el", "\033[K"); }
void cap_ed(buf *b) { emit_or(b, "ed", "\033[J"); }
void cap_sc(buf *b) { emit_or(b, "sc", "\0337"); }
void cap_rc(buf *b) { emit_or(b, "rc", "\0338"); }
void cap_smam(buf *b) { emit_or(b, "smam", "\033[?7h"); }
void cap_rmam(buf *b) { emit_or(b, "rmam", "\033[?7l"); }
/* Bracketed paste has no VT100 fallback: enabling a mode the terminal does
   not know would not produce the markers anyway, so absence means "off". */
void cap_be(buf *b) { emit(b, "BE"); }
void cap_bd(buf *b) { emit(b, "BD"); }
