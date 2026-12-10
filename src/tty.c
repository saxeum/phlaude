/* tty.c -- styling, width, column arithmetic, raw mode, the keyboard. */
#define _GNU_SOURCE
#include <errno.h>
#include <langinfo.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#include "tty.h"

static int g_cbreak;
static struct termios g_tio;

int g_tty = 0; /* stderr is a terminal */
int g_ui = 0;  /* stdin+stdout+stderr are all terminals: draw the bar */
/* Thinking gets a register nothing else uses: grey italic, indented. Dim on
   its own would collide with the harness's own meta lines (footer, timings). */

/* Terminal width in columns; the footer and the thinking block both wrap
   against it. 80/100 are only fallbacks for a pipe. */
int term_width(void) {
  int width = g_tty ? 80 : 100;
  struct winsize ws;
  /* accept anything down to a usable 20 columns: the footer clips against
     this and a wrong (too-wide) value makes it wrap into the status bar */
  if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20) width = (int)ws.ws_col;
  return width;
}

/* Terminal height in rows; 24 only when there is no tty to ask. */
int term_rows(void) {
  int rows = g_tty ? 24 : 24;
  struct winsize ws;
  if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 5) rows = (int)ws.ws_row;
  return rows;
}

int utf8_locale(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *cs = nl_langinfo(CODESET);
    cached = cs && (!strcmp(cs, "UTF-8") || !strcasecmp(cs, "utf8"));
  }
  return cached;
}

/* The glyph at s[0..n) (n >= 1): its byte length -- a lead byte and the
   continuation bytes after it -- and, in *cols, the screen columns it takes.
   Under a UTF-8 locale that is wcwidth: 2 for CJK and emoji, 0 for a
   combining mark, and 1 for anything it cannot place, so a stray byte still
   advances. Outside UTF-8 wcwidth knows no non-ASCII, so every glyph is 1. */
size_t glyph_len(const char *s, size_t n, int *cols) {
  size_t len = 1;
  while (len < n && ((unsigned char)s[len] & 0xC0) == 0x80) len++;
  *cols = 1;
  if (len > 1 && utf8_locale()) {
    wchar_t wc;
    mbstate_t st = {0};
    if (mbrtowc(&wc, s, len, &st) == len) {
      int w = wcwidth(wc);
      if (w >= 0) *cols = w;
    }
  }
  return len;
}

/* Screen columns in s[0..n); escape sequences (colour) cost none. */
size_t disp_cols(const char *s, size_t n) {
  size_t cols = 0;
  int state = 0;
  for (size_t i = 0; i < n;) {
    if (ansi_skip(&state, (unsigned char)s[i])) { i++; continue; }
    int w;
    i += glyph_len(s + i, n - i, &w);
    cols += (size_t)w;
  }
  return cols;
}

volatile sig_atomic_t g_cancel;
static volatile sig_atomic_t g_winch;

/* A resize does not redraw anything by itself: the default SIGWINCH action is
   ignore, so the pinned footer would stay at its old rows (stranding dead rows
   below it) until the next Enter. Catch it and let the UI redraw on the next
   read. Installed only when the bar is pinned (g_ui), so a piped run is
   untouched. */
static void on_sigwinch(int sig) {
  (void)sig;
  g_winch = 1;
}

/* 1 if a SIGWINCH arrived since the last call, and clears it. */
int tty_winch(void) {
  if (!g_winch) return 0;
  g_winch = 0;
  return 1;
}

void tty_restore(void) {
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
void tty_cbreak(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_sigint; /* sa_flags stays 0: read() returns EINTR */
  sigaction(SIGINT, &sa, NULL);
  if (g_ui) {
    struct sigaction sw;
    memset(&sw, 0, sizeof sw);
    sw.sa_handler = on_sigwinch;
    sigaction(SIGWINCH, &sw, NULL);
  }

  /* The keyboard is chat's for the whole session: the prompt editor and the
     turn both read raw keys, so ESC and ^C reach chat and a wedged command is
     cancellable. tty_cooked() hands the terminal back between reads. */
  if (g_cbreak || !isatty(0)) return;
  if (tcgetattr(0, &g_tio) < 0) return;
  struct termios t = g_tio;
  t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
  t.c_cc[VMIN] = 1;
  t.c_cc[VTIME] = 0;
  if (tcsetattr(0, TCSAFLUSH, &t) == 0) g_cbreak = 1;
}

int tty_raw(void) { return g_cbreak; }

void tty_cooked(void) {
  tty_restore();
  signal(SIGINT, SIG_DFL);
}

/* Consume one pending key, if any. ESC sets *esc. Returns 1 if consumed.
   During a turn the keyboard is a single control: typeahead is discarded, so
   a stray key cannot leak into the next prompt. */
int key_poll(int timeout_ms, int *esc) {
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
void ewf(const char *color, const char *fmt, ...) {
  if (color) fputs(color, stderr);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  if (color) fputs(C_RST, stderr);
}

/* One machine for the escape sequences a careless or hostile program can emit:
   ESC [ ... final byte, and ESC ] ... BEL (OSC, which can retitle the terminal
   or write the clipboard). Both the live output filter and the prompt
   sanitiser want the same rules, so both drive this. */
int ansi_skip(int *state, unsigned char c) {
  switch (*state) {
    case 1: *state = (c == '[') ? 2 : (c == ']') ? 3 : 0; return 1;
    case 2: if (c >= '@' && c <= '~') *state = 0; return 1;
    case 3: *state = (c == 0x07) ? 0 : (c == 0x1b) ? 4 : 3; return 1;
    case 4: *state = (c == '\\') ? 0 : 3; return 1;
    default: break;
  }
  if (c == 0x1b) { *state = 1; return 1; }
  return 0;
}
