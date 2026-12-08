/* tty.h -- everything that knows the terminal is a terminal: styling, width,
   column arithmetic, escape-sequence handling, raw mode and the keyboard. */
#ifndef CHAT_TTY_H
#define CHAT_TTY_H

#include <signal.h>
#include <stddef.h>

extern int g_tty; /* stderr is a terminal: emit colour */
extern int g_ui;  /* stdin+stdout+stderr all are: draw the prompt and footer */
extern volatile sig_atomic_t g_cancel; /* set by ESC or ^C during a turn */

#define C_DIM (g_tty ? "\033[2m" : "")
#define C_RST (g_tty ? "\033[0m" : "")
#define C_TOOL (g_tty ? "\033[1;36m" : "")
#define C_ERR (g_tty ? "\033[1;31m" : "")
#define C_USER (g_tty ? "\033[1;32m" : "")
#define C_WARN (g_tty ? "\033[33m" : "")
/* Thinking gets a register nothing else uses: grey italic. Dim alone would
   collide with the harness's own meta lines (footer, timings). */
#define C_THINK (g_tty ? "\033[2m\033[3m\033[38;5;244m" : "")
#define C_THINK_H (g_tty ? "\033[2m\033[38;5;246m" : "")

/* Write to stderr, wrapped in colour when given one. */
void ewf(const char *color, const char *fmt, ...);

int term_width(void);   /* columns; 80/100 only as a pipe fallback */
int term_rows(void);    /* rows; 24 only as a pipe fallback */
int utf8_locale(void);  /* can we emit box-drawing and ellipses? */
size_t disp_cols(const char *s, size_t n); /* screen columns in s[0..n) */
size_t take_cols(const char *s, size_t n, size_t maxcols); /* byte offset */

/* One state machine for terminal escape sequences, shared by the live output
   filter and the prompt sanitiser. Returns nonzero if c was consumed. */
int ansi_skip(int *state, unsigned char c);

/* 1 if a SIGWINCH arrived since the last call (and clears it). Installed only
   when the pinned bar is active; a resized terminal must be relaid out. */
int tty_winch(void);

void tty_restore(void);
void tty_cbreak(void); /* no echo, no line buffering: ESC arrives alone (a turn
                          takes the keyboard even under --panes) */
void tty_cooked(void);
int tty_raw(void);   /* in raw mode: the keyboard is ours to read */

/* Consume one pending key, if any. ESC sets *esc. Returns 1 if consumed.
   Active during a turn even under --panes, so ESC and ^C can still cancel a
   running tool; the prompt itself is where the pane view yields the keyboard. */
int key_poll(int timeout_ms, int *esc);

#endif
