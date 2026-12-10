/* ui.c -- the footer, the prompt, the query history, the line editor. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "api.h"
#include "caps.h"
#include "ctx.h"
#include "git.h"
#include "tty.h"
#include "ui.h"
#include "util.h"

/* ------------------------------------------------- pinned status bar

   The footer is a real bottom bar: status_init() reserves the last rows with a
   DECSTBM scroll region, so transcript output (stdout/stderr) scrolls above a
   footer that stays put. status_refresh() repaints it in place after each
   request and tool run, so the numbers move during a turn instead of only at
   the end. Everything degrades to the old inline layout when not pinned (no
   tty, a pipe, or a terminal too short). */
#define ST_FOOT_ROWS 3 /* the footer's own lines */
static int g_pinned;
static const FooterStats *g_last_fs; /* current stats, for a resize redraw */
/* A braille spinner for the first footer cell. It spins only while a turn is
   busy (streaming or running a tool), so the bar doubles as a "working" light;
   idle it rests on a dim dot. */
static const char *const SPIN[] = {"\xe2\xa0\x8b", "\xe2\xa0\x99",
                                   "\xe2\xa0\xb9", "\xe2\xa0\xb8",
                                   "\xe2\xa0\xbc", "\xe2\xa0\xb4",
                                   "\xe2\xa0\xa6", "\xe2\xa0\xa7",
                                   "\xe2\xa0\x87", "\xe2\xa0\x8f"};
static int g_spin_frame; /* advanced by status_tick(), not by the clock */
static int g_busy; /* a turn is streaming or running a tool: spin the light */

/* Draw the leading spinner cell on the current row: a green spinner while a
   turn is busy, a dim dot when idle. Always exactly one column + a space, so
   the folder status never shifts. */
static void draw_spinner(buf *b, int busy) {
  if (!g_ui || !g_pinned) return;
  if (busy) {
    buf_adds(b, C_USER);
    buf_adds(b, utf8_locale() ? SPIN[g_spin_frame % 10] : "*");
  } else {
    buf_adds(b, C_DIM);
    buf_adds(b, utf8_locale() ? "\xc2\xb7" : "-");
  }
  buf_adds(b, C_RST);
  buf_addc(b, ' ');
}
static int g_last_bottom = -1;       /* tx_bottom at the last layout, so a
                                        resize can clear the rows we vacated */
static GitInfo g_git; /* cached repo state for footer line 1 */

static void footer_text(buf *b, const FooterStats *fs); /* defined below */

int status_pinned(void) { return g_pinned; }

/* Rescan the repo for the footer. Called once per prompt (an idle boundary),
   never mid-stream: a git fork per redraw would be far too costly. */
void status_git_refresh(void) { git_status(&g_git); }

/* The scroll region is rows 1..tx_bottom (the prompt lives on tx_bottom and
   scrolls with the transcript); the footer occupies the rows below it. */
static int st_tx_bottom(void) { return term_rows() - ST_FOOT_ROWS; }
static int st_foot_top(void) { return st_tx_bottom() + 1; }

/* Append s[0,n) to dst, stopping after width display columns. Escape
   sequences are copied verbatim and cost no columns, so colour survives. */
static void clip_line(buf *dst, const char *s, size_t n, int width) {
  int state = 0, cols = 0;
  for (size_t i = 0; i < n;) {
    unsigned char c = (unsigned char)s[i];
    if (ansi_skip(&state, c)) {
      buf_addc(dst, (char)c); /* a control byte: emit as-is, costs nothing */
      i++;
      continue;
    }
    int w; /* a whole glyph at a time, so one is never cut in half */
    size_t g = glyph_len(s + i, n - i, &w);
    if (cols + w > width) {
      buf_adds(dst, "\033[0m"); /* close any colour we cut mid-way */
      return;
    }
    buf_add(dst, s + i, g);
    cols += w;
    i += g;
  }
}

/* Paint the footer lines at their reserved rows; the cursor is saved/restored
   around it so a stream mid-write keeps its place. Lines are hard-clipped to
   the width so the bar can never wrap into itself or scroll the screen. */
static void draw_footer_bar(const FooterStats *fs) {
  buf b = {0};
  cap_sc(&b); /* save cursor */
  cap_rmam(&b); /* autowrap off: an overlong footer line clips
                                   at the edge instead of wrapping into the
                                   bar (or scrolling) on a narrow terminal */
  /* re-assert the region every draw: a resize changes term_rows() and the
     reserved rows must follow, and a stray region reset is repaired here.
     The sequence is the terminal's own change_scroll_region, not a guessed
     one (ncurses' rule: a capability we do not have is not used). */
  cap_csr(&b, 0, st_tx_bottom() - 1);
  /* If the reserved rows moved (a resize), the rows we vacated still hold the
     old bar or prompt. Wipe from the higher of the two prompt rows down, before
     writing the new bar, so nothing stale lingers in the transcript area. */
  int now = st_tx_bottom();
  if (g_last_bottom >= 0 && g_last_bottom != now) {
    cap_cup(&b, (g_last_bottom < now ? g_last_bottom : now) - 1, 0);
    cap_ed(&b);
  }
  g_last_bottom = now;
  int width = term_width();
  /* render the footer, then clip it line by line to the width */
  buf ft = {0};
  buf_adds(&ft, C_DIM);
  footer_text(&ft, fs);
  /* Address each footer row with a CUP, never a newline: the cursor is below
     the scroll region's bottom margin here, and a line feed there scrolls the
     region and yanks the cursor back up to the margin (a real terminal does
     this; so the second and third footer lines would land on the prompt row).
     An absolute move is immune to that. */
  int row = st_foot_top();
  for (size_t i = 0, start = 0; i <= ft.n; i++) {
    if (i < ft.n && ft.p[i] != '\n') continue;
    cap_cup(&b, row - 1, 0); /* caps are 0-based */
    cap_el(&b);              /* clear the row before we write it */
    clip_line(&b, ft.p + start, i - start, width);
    row++;
    start = i + 1;
  }
  buf_free(&ft);
  buf_adds(&b, C_RST);
  cap_ed(&b);   /* no stale tails */
  cap_smam(&b); /* autowrap back on */
  cap_rc(&b);   /* restore cursor */
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

void status_init(const FooterStats *fs) {
  if (!g_ui) return;
  if (term_rows() < ST_FOOT_ROWS + 5) return; /* too short to pin */
  caps_init();
  if (!caps_has_csr()) return; /* no scroll region: keep the inline layout */
  g_pinned = 1;
  atexit(status_fini); /* a die() or a stray path must not leave the region set */
  buf b = {0};
  cap_csr(&b, 0, st_tx_bottom() - 1); /* transcript scrolls */
  cap_cup(&b, st_tx_bottom() - 1, 0); /* park on prompt row */
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
  draw_footer_bar(fs);
}

void status_fini(void) {
  if (!g_pinned) return;
  g_pinned = 0;
  buf b = {0};
  cap_csr(&b, 0, term_rows() - 1); /* full-screen region again */
  cap_cup(&b, st_foot_top() - 1, 0);
  cap_ed(&b); /* clear the reserved rows */
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

void status_refresh(const FooterStats *fs) {
  g_last_fs = fs;
  if (!g_pinned) return;
  draw_footer_bar(fs);
}

/* Mark the session busy/idle: (un)light the spinner. Cheap; call at the turn
   boundary, not per token. A redraw happens at the next status_tick(). */
void status_set_busy(int busy) { g_busy = busy; }

/* Advance the spinner and repaint if the session is busy. Safe to call often
   (it early-returns when idle or unpinned); the busy loops call it on a short
   poll so the light animates. No-op in one-shot/piped runs. */
void status_tick(void) {
  if (!g_pinned || !g_last_fs || !g_busy) return;
  /* The busy loops call this every few ms; repaint at ~10fps so the spinner
     animates without redrawing the bar hundreds of times a second. */
  static double last;
  double t = now_s();
  if (last != 0.0 && t - last < 0.09) return;
  last = t;
  g_spin_frame = (g_spin_frame + 1) % 10;
  draw_footer_bar(g_last_fs);
}

/* A resize moved the terminal out from under us: reassert the scroll region at
   the new height and repaint the bar where it now belongs. Called from the
   editor when read() is interrupted by SIGWINCH, so the bar follows a drag of
   the window instead of stranding dead rows below it until the next Enter. */
static void status_on_resize(void) {
  if (!g_pinned || !g_last_fs) return;
  /* Shrunk below the pinning threshold: there is no room for a bar and a
     transcript. Release the scroll region (full screen again) and drop the
     pin, so the transcript flows normally rather than into a 1-row region.
     It will not re-pin until the next session; a bar mid-session is not worth
     an inconsistent region. */
  if (term_rows() < ST_FOOT_ROWS + 5) {
    buf r = {0};
    cap_csr(&r, 0, term_rows() - 1);
    cap_cup(&r, term_rows() - 1, 0);
    cap_ed(&r);
    fflush(stdout);
    (void)!write(1, r.p, r.n);
    buf_free(&r);
    g_pinned = 0;
    return;
  }
  /* draw_footer_bar() reasserts the region at the new height, wipes the rows
     we vacated (g_last_bottom tracks them) and repaints the bar; its cap_rc
     restores the cursor to wherever it was, which after a resize is the old
     prompt row. Park it on the prompt row's new home so the caller's redraw
     lands there instead of on a stranded row. */
  draw_footer_bar(g_last_fs);
  buf b = {0};
  cap_cup(&b, st_tx_bottom() - 1, 0);
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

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
    size_t skip = 0; /* drop head glyphs until the tail fits after the mark */
    while (cols > maxcols - 1 && skip < p.n) {
      int w;
      skip += glyph_len(p.p + skip, p.n - skip, &w);
      cols -= (size_t)w;
    }
    buf_adds(b, utf8_locale() ? "\xe2\x80\xa6" : "~");
    buf_add(b, p.p + skip, p.n - skip);
  } else {
    buf_adds(b, p.p ? p.p : "");
  }
  buf_free(&p);
}

/* The context fill: a bar whose width tracks ctx against the eviction budget
   (the token ceiling the conversation is actually managed against), not the
   raw 1M window. Green under 60%, amber approaching the budget, red at or over
   it. A hairline glyph marks the low-water mark eviction compacts down to. */
static void ctx_bar(buf *b, long ctx) {
  long budget = ctx_budget_tokens();
  long low = ctx_watermark();
  double frac = budget > 0 ? (double)ctx / (double)budget : 0.0;
  if (frac > 1.0) frac = 1.0;
  const int W = 12;
  int fill = (int)(frac * W + 0.5);
  int mark = budget > 0 ? (int)((double)low / (double)budget * W + 0.5) : W;
  if (mark < 0) mark = 0;
  if (mark > W) mark = W;

  const char *col = frac >= 1.0 ? C_ERR : frac >= 0.6 ? "\033[33m" : C_USER;
  buf_adds(b, col);
  buf_addc(b, '[');
  for (int i = 0; i < W; i++) {
    if (i == mark) buf_adds(b, "\xc2\xb7"); /* low-water mark */
    else if (i < fill) buf_adds(b, "\xe2\x96\x88"); /* full block */
    else buf_adds(b, "\xc2\xb7");
  }
  buf_addc(b, ']');
  buf_adds(b, C_RST);
  buf_adds(b, C_DIM);
  buf_addf(b, " %ld/%ld", ctx, budget);
}

static void footer_text(buf *b, const FooterStats *fs) {
  /* line 1: working directory, then the repo state */
  int width = term_width();
  buf git = {0};
  git_render(&git, &g_git);
  size_t gcols = disp_cols(git.p ? git.p : "", git.n);
  size_t room = width > 1 ? (size_t)width - 1 : 0;
  /* the spinner owns the first two columns; the folder status follows it */
  if (g_ui && g_pinned && room >= 2) {
    draw_spinner(b, g_busy);
    room -= 2;
  }
  cwd_str(b, gcols < room ? room - gcols : 0);
  if (git.n) buf_add(b, git.p, git.n);
  buf_free(&git);
  if (g_ui) cap_el(b);
  buf_addc(b, '\n');

  /* line 2: session totals, cache rate, cost, context bar, model, state */
  buf_adds(b, "\xe2\x86\x91");
  tok_str(b, fs->in);
  buf_adds(b, " \xe2\x86\x93");
  tok_str(b, fs->out);
  buf_adds(b, " R");
  tok_str(b, fs->cached);
  buf_adds(b, " CH");
  if (fs->in) buf_addf(b, "%.0f%%", 100.0 * (double)fs->cached / (double)fs->in);
  else buf_adds(b, "0%");
  if (fs->ptok) buf_addf(b, " (last %.0f%%)",
                         100.0 * (double)fs->last_cached / (double)fs->ptok);
  if (fs->cost < 0.01) buf_addf(b, " $%.4f", fs->cost);
  else buf_addf(b, " $%.3f", fs->cost);
  buf_addc(b, ' ');
  ctx_bar(b, fs->ctx);
  buf_adds(b, "  ");
  buf_adds(b, model_name());
  buf_addc(b, ' ');
  if (fs->cancelled) {
    buf_adds(b, C_ERR);
    buf_adds(b, "\xe2\x80\xa2");
    buf_adds(b, C_DIM);
  } else {
    buf_adds(b, "\xe2\x80\xa2");
  }
  if (g_ui) cap_el(b);
  buf_addc(b, '\n');

  /* line 3: last turn's speed and what happened to the context */
  if (fs->ttft > 0) buf_addf(b, "TTFT %.2fs", fs->ttft);
  else buf_adds(b, "TTFT \xe2\x80\x94");
  buf_adds(b, " \xc2\xb7 ");
  if (fs->tok_s > 0) buf_addf(b, "%.1f tok/s", fs->tok_s);
  else buf_adds(b, "\xe2\x80\x94 tok/s");
  buf_addf(b, " \xc2\xb7 %ld tok out", fs->turn_out);
  if (fs->reason) buf_addf(b, " (%ld think)", fs->reason);
  if (fs->reqs) buf_addf(b, " \xc2\xb7 %d req", fs->reqs);
  if (fs->calls) buf_addf(b, " \xc2\xb7 %d tool", fs->calls);
  if (fs->evict_events)
    buf_addf(b, " \xc2\xb7 compacted %dx", fs->evict_events);
  if (fs->cancelled) buf_adds(b, " \xc2\xb7 cancelled");
  if (g_ui) cap_el(b);
}

/* Footer as three plain lines, for one-shot use and piped stdin. */
void footer_put(const FooterStats *fs) {
  buf b = {0};
  buf_adds(&b, C_DIM);
  footer_text(&b, fs);
  buf_adds(&b, C_RST);
  buf_addc(&b, '\n');
  fwrite(b.p, 1, b.n, stderr);
  fflush(stderr);
  buf_free(&b);
}

/* Prompt on the current row with the three footer lines under it, each
   written front to back in a single write() so the prompt appears only once
   the footer exists: anything typed after that lands on the prompt line. */
void draw_prompt(const FooterStats *fs) {
  buf b = {0};
  if (g_pinned) {
    /* the prompt sits on the last row of the scroll region; the footer is a
       fixed bar below it and is refreshed separately */
    cap_cup(&b, st_tx_bottom() - 1, 0);
    buf_addc(&b, '\r');
    cap_el(&b);
    buf_adds(&b, C_USER);
    buf_adds(&b, "> ");
    buf_adds(&b, C_RST);
    fflush(stdout);
    (void)!write(1, b.p, b.n);
    buf_free(&b);
    draw_footer_bar(fs);
    return;
  }
  buf_addc(&b, '\r');
  cap_el(&b); /* wipe the row */
  buf_addc(&b, '\n');
  buf_adds(&b, C_DIM);
  footer_text(&b, fs);
  buf_adds(&b, C_RST);
  buf_addc(&b, '\r');
  cap_cuu(&b, 3); /* three lines up: the prompt row */
  buf_adds(&b, C_USER);
  buf_adds(&b, "> ");
  buf_adds(&b, C_RST);
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

/* ---------------------------------------------------------------- history */

/* Earlier queries, newest last. In memory for the session only. */
static char **g_hist;
static int g_nhist, g_cap_hist;

void hist_push(const char *s) {
  if (!s || !*s) return;
  if (g_nhist && !strcmp(g_hist[g_nhist - 1], s)) return; /* no repeats */
  if (g_nhist == g_cap_hist) {
    g_cap_hist = g_cap_hist ? g_cap_hist * 2 : 32;
    g_hist = realloc(g_hist, (size_t)g_cap_hist * sizeof *g_hist);
    if (!g_hist) die("out of memory");
  }
  g_hist[g_nhist++] = xstrdup(s);
}

void hist_free(void) {
  for (int i = 0; i < g_nhist; i++) free(g_hist[i]);
  free(g_hist);
  g_hist = NULL;
  g_nhist = g_cap_hist = 0;
}

/* Drop escape sequences and control bytes from a line of input: an arrow key
   echoed by the terminal must never become part of a user message. */
void sanitize_line(char *s) {
  int state = 0;
  size_t w = 0;
  for (size_t i = 0; s[i]; i++) {
    unsigned char c = (unsigned char)s[i];
    if (ansi_skip(&state, c)) continue;
    if (c == '\t' || c >= 0x20) s[w++] = (char)c;
  }
  s[w] = 0;
}

/* ------------------------------------------------------------- the editor

   The prompt is a block of rows at the bottom of the scroll region (pinned)
   or the current rows (inline). Its text may contain newlines (a pasted
   block) and may be wider than the terminal, so it wraps over as many rows as
   it needs; when it is taller than the region, a window follows the caret.
   Every row carries a two-column prefix (" > " on the first row, spaces on the
   rest), so a row's content is the same width throughout and `avail` is the
   width every row can use. */

static int g_pblock_top = -1; /* pinned: 0-based top screen row of the block */
static int g_pcaret_row = 0;  /* inline: the caret's row within the block */

/* Lay text out over rows of `avail` columns (the prefix is not counted),
   wrapping at the width and starting a new row at each '\n'. Sets cr/cc
   with the caret's row and column (0-based; the caret sits before byte `cur`),
   and returns the row count. *starts_out gets a malloc'd array of row-start
   byte offsets, caller frees. */
static int prompt_layout(const char *text, size_t len, size_t cur, int avail,
                         int *cr, int *cc, size_t **starts_out) {
  size_t cap = 16;
  size_t *starts = malloc(cap * sizeof *starts);
  if (!starts) die("out of memory");
  starts[0] = 0;
  int r = 0, col = 0;
  size_t i = 0;
  while (i < len) {
    if (i <= cur) { *cr = r; *cc = col; } /* last glyph start at/before cur */
    if (text[i] == '\n') {
      r++, col = 0, i++;
    } else {
      int w; /* a wide glyph that does not fit starts the next row whole */
      size_t g = glyph_len(text + i, len - i, &w);
      if (col + w <= avail || col == 0) { col += w; i += g; continue; }
      r++, col = 0;
    }
    if ((size_t)r >= cap) {       /* a new row: record where it begins */
      cap *= 2;
      starts = realloc(starts, cap * sizeof *starts);
      if (!starts) die("out of memory");
    }
    starts[r] = i;
  }
  if (cur >= len) { *cr = r; *cc = col; }
  *starts_out = starts;
  return r + 1;
}

/* Byte range [s,e) of block row k for drawing: the row's bytes minus a
   trailing explicit newline (which is a break, not content). */
static void row_span(const char *text, size_t len, const size_t *starts,
                     int rows, int k, size_t *s, size_t *e) {
  *s = starts[k];
  *e = (k + 1 < rows) ? starts[k + 1] : len;
  if (*e > *s && text[*e - 1] == '\n') (*e)--;
}

/* Wipe the prompt block. Pinned clears each row in the region (leaving the
   footer below alone); inline climbs to the block top and clears to the end
   of the screen, since nothing is drawn below an inline prompt. */
static void prompt_rewind(void) {
  buf b = {0};
  if (g_pinned) {
    int region = st_tx_bottom();
    int top = g_pblock_top >= 0 ? g_pblock_top : region - 1;
    for (int r = top; r < region; r++) { cap_cup(&b, r, 0); cap_el(&b); }
    cap_cup(&b, region - 1, 0);
    g_pblock_top = -1;
  } else {
    cap_cuu(&b, g_pcaret_row);
    buf_addc(&b, '\r');
    cap_ed(&b);
    g_pcaret_row = 0;
  }
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

/* After Enter: wipe the block and reprint the line, drawn by us so escape
   junk can never reach the transcript. NULL means the line was empty: just
   clear the block. The text may contain newlines; the terminal wraps it and
   the region scrolls naturally. */
void prompt_done(const char *text) {
  prompt_rewind();
  if (!text) return;
  buf b = {0};
  buf_adds(&b, C_USER);
  buf_adds(&b, "> ");
  buf_adds(&b, C_RST);
  buf_adds(&b, text);
  buf_addc(&b, '\n');
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

/* While editing: redraw the whole block and park the caret. Pinned addresses
   every row with a CUP inside the scroll region; inline moves relatively from
   the caret it last left. */
static void prompt_redraw(const char *text, size_t len, size_t cur_bytes,
                          const FooterStats *fs) {
  int width = term_width();
  int avail = width > 3 ? width - 3 : 1;
  int cr = 0, cc = 0;
  size_t *starts = NULL;
  int rows = prompt_layout(text, len, cur_bytes, avail, &cr, &cc, &starts);

  buf b = {0};
  /* Autowrap off while painting: should the terminal measure a glyph wider
     than wcwidth did (its Unicode tables are its own), the row clips at the
     edge instead of wrapping and scrolling the region under the block. */
  cap_rmam(&b);
  if (g_pinned) {
    int region = st_tx_bottom();          /* rows available in the region */
    int view = rows < region ? rows : region; /* rows we can show */
    int vtop = 0;                         /* first block row shown */
    if (cr >= view) vtop = cr - view + 1;
    if (rows > view && vtop > rows - view) vtop = rows - view;
    int top = region - view;              /* 0-based screen row of the first */
    int clear_top = g_pblock_top >= 0 && g_pblock_top < top ? g_pblock_top : top;
    for (int r = clear_top; r < region; r++) { cap_cup(&b, r, 0); cap_el(&b); }
    g_pblock_top = top;
    for (int k = 0; k < view; k++) {
      int br = vtop + k;
      cap_cup(&b, top + k, 0);
      buf_adds(&b, C_USER);
      buf_adds(&b, br == 0 ? "> " : "  ");
      buf_adds(&b, C_RST);
      size_t s, e;
      row_span(text, len, starts, rows, br, &s, &e);
      buf_add(&b, text + s, e - s);
    }
    cap_cup(&b, top + (cr - vtop), 2 + cc);
  } else {
    /* inline (a short terminal or a terminfo without a scroll region): no
       reserved rows, so the block sits on the current rows and the footer is
       redrawn underneath it. Each row is prefix + avail columns = width-1,
       one physical line, so nothing auto-wraps. */
    cap_cuu(&b, g_pcaret_row);   /* up to the block top */
    buf_addc(&b, '\r');
    cap_ed(&b);
    for (int k = 0; k < rows; k++) {
      buf_adds(&b, C_USER);
      buf_adds(&b, k == 0 ? "> " : "  ");
      buf_adds(&b, C_RST);
      size_t s, e;
      row_span(text, len, starts, rows, k, &s, &e);
      buf_add(&b, text + s, e - s);
      buf_addc(&b, '\n');
    }
    buf_adds(&b, C_DIM);
    footer_text(&b, fs);         /* three lines, ending on the footer's last */
    buf_adds(&b, C_RST);
    cap_cuu(&b, 3 + (rows - 1 - cr)); /* back up to the caret's row */
    buf_addc(&b, '\r');
    if (2 + cc) cap_cuf(&b, 2 + cc);
    g_pcaret_row = cr;
  }
  cap_smam(&b);
  free(starts);
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

/* Turn bracketed paste on (while the editor runs, so a pasted block arrives
   wrapped in \e[200~ .. \e[201~) and off again. No-op on a terminal whose
   terminfo has no BE, matching the "do not use a capability we do not have"
   rule; there paste still splits at the first newline. */
static void paste_mode(int on) {
  static int active;
  caps_init(); /* terminfo must be open even in the inline layout (no pin) */
  buf b = {0};
  if (on) {
    if (active) { buf_free(&b); return; }
    cap_be(&b);
    if (!b.n) { buf_free(&b); return; } /* the terminal cannot do it */
    active = 1;
  } else {
    if (!active) { buf_free(&b); return; }
    cap_bd(&b);
    active = 0;
  }
  fflush(stdout);
  (void)!write(1, b.p, b.n);
  buf_free(&b);
}

/* Read one line on a terminal: type, backspace, ^U, ^D, Left/Right/Home/End
   to move the caret, and Up/Down to walk the queries already sent. Nothing is
   left for the tty to echo, which is also why arrow keys can no longer inject
   junk into a message. */
ptrdiff_t read_line_ui(char **out, size_t *cap, const FooterStats *fs) {
  buf b = {0};
  size_t cur = 0;  /* caret: a byte offset into b [0..b.n] */
  buf draft = {0}; /* what was being typed before the first Up */
  int hist = -1;   /* -1: the line being typed; else an index into g_hist */
  int in_paste = 0; /* inside \e[200~ .. \e[201~: keep newlines literally */
  int last_cr = 0;  /* a '\r' just before, so a following '\n' is not doubled */

  g_last_fs = fs;
  tty_cbreak();
  paste_mode(1);
  for (;;) {
    if (tty_winch()) { /* a resize: relayout to the new height/width */
      status_on_resize();
      prompt_redraw(b.p ? b.p : "", b.n, cur, fs);
    }
    unsigned char c;
    if (read(0, &c, 1) != 1) {
      if (errno == EINTR) continue; /* SIGWINCH (or a signal): loop, redraw */
      paste_mode(0);
      tty_cooked();
      buf_free(&b);
      buf_free(&draft);
      return -1;
    }

    if (in_paste && c != 0x1b) { /* a pasted block: literal bytes, no redraw */
      /* Newlines arrive as LF or CRLF; keep one '\n'. Other control bytes
         (a stray escape's tail, a bell) are dropped, like sanitize_line. */
      if (c == '\r') {
        buf_insert(&b, cur, '\n');
        cur++;
        last_cr = 1;
      } else if (c == '\n') {
        if (!last_cr) { buf_insert(&b, cur, '\n'); cur++; }
        last_cr = 0;
      } else {
        if (c == '\t' || c >= 0x20) { buf_insert(&b, cur, (char)c); cur++; }
        last_cr = 0;
      }
      continue;
    }
    if (c == '\n' || c == '\r') {
      break; /* prompt_done() draws the committed line and its newline */
    }
    if (c == 0x04) { /* ^D */
      if (!b.n) {
        paste_mode(0);
        tty_cooked();
        buf_free(&b);
        buf_free(&draft);
        return -1;
      }
      continue;
    }
    if (c == 0x7f || c == 0x08) { /* backspace: delete the glyph left of the caret */
      if (cur) {
        size_t n = cur - 1;
        while (n > 0 && ((unsigned char)b.p[n] & 0xC0) == 0x80) n--; /* glyph start */
        memmove(b.p + n, b.p + cur, b.n - cur);
        b.n -= cur - n;
        cur = n;
        b.p[b.n] = 0;
        prompt_redraw(b.p, b.n, cur, fs);
      }
      continue;
    }
    if (c == 0x15) { /* ^U: clear the whole line */
      b.n = 0;
      cur = 0;
      prompt_redraw("", 0, 0, fs);
      continue;
    }
    if (c == 0x01) { cur = 0; prompt_redraw(b.p ? b.p : "", b.n, cur, fs); continue; }       /* ^A home */
    if (c == 0x05) { cur = b.n; prompt_redraw(b.p ? b.p : "", b.n, cur, fs); continue; }     /* ^E end */
    if (c == 0x1b) { /* ESC, and the CSI/SS3 sequences that begin with it */
      /* Read exactly one sequence so back-to-back keys (ESC[A ESC[A) are not
         swallowed: the second byte decides. A final byte in 0x40..0x7e ends
         it; a parameter byte keeps the read going until the final arrives. */
      unsigned char s[8] = {0};
      int got = 0, fin = -1, par = 0;
      struct pollfd p = {0, POLLIN, 0};
      while (got < 2 && poll(&p, 1, 40) > 0 && read(0, &s[got], 1) == 1) got++;
      if (got == 2 && (s[0] == '[' || s[0] == 'O')) {
        int b = s[1];
        if (b >= 0x40 && b <= 0x7e) {
          fin = b;
        } else { /* parameter byte(s): count what we have, read to the final */
          if (b >= '0' && b <= '9') par = b - '0';
          while (got < (int)sizeof s && poll(&p, 1, 40) > 0 &&
                 read(0, &s[got], 1) == 1) {
            int d = s[got++];
            if (d >= 0x40 && d <= 0x7e) { fin = d; break; }
            if (d >= '0' && d <= '9') par = par * 10 + (d - '0');
          }
        }
      }

      int home = fin == 'H' || (fin == '~' && (par == 1 || par == 7));
      int end_ = fin == 'F' || (fin == '~' && (par == 4 || par == 8));

      if (fin == '~' && par == 200) { /* begin bracketed paste */
        in_paste = 1;
      } else if (fin == '~' && par == 201) { /* end: redraw the whole block */
        in_paste = 0;
        prompt_redraw(b.p ? b.p : "", b.n, cur, fs);
      } else if (in_paste) {
        /* inside a paste, a stray escape is not a key: drop it */
        last_cr = 0;
      } else if (got == 1) { /* a lone ESC: clear the line */
        b.n = 0;
        cur = 0;
        prompt_redraw("", 0, 0, fs);
      } else if (fin == 'A' || fin == 'B') { /* Up/Down: walk the history */
        int want_up = fin == 'A';
        if (want_up && g_nhist) {
          if (hist < 0) { /* keep the half-typed line for when we come back */
            buf_free(&draft);
            draft = (buf){0};
            buf_add(&draft, b.p ? b.p : "", b.n);
            hist = g_nhist - 1;
          } else if (hist > 0) {
            hist--;
          }
          buf_free(&b);
          b = (buf){0};
          buf_adds(&b, g_hist[hist]);
          cur = b.n;
          prompt_redraw(b.p, b.n, cur, fs);
        } else if (!want_up && hist >= 0) {
          hist++;
          if (hist >= g_nhist) hist = -1;
          buf_free(&b);
          b = (buf){0};
          if (hist < 0) buf_copy(&b, &draft);
          else buf_adds(&b, g_hist[hist]);
          cur = b.n;
          prompt_redraw(b.p ? b.p : "", b.n, cur, fs);
        }
      } else if (fin == 'C' && cur < b.n) { /* Right: one glyph */
        size_t n = cur + 1;
        while (n < b.n && ((unsigned char)b.p[n] & 0xC0) == 0x80) n++;
        cur = n;
        prompt_redraw(b.p, b.n, cur, fs);
      } else if (fin == 'D' && cur) { /* Left: one glyph */
        size_t n = cur - 1;
        while (n > 0 && ((unsigned char)b.p[n] & 0xC0) == 0x80) n--;
        cur = n;
        prompt_redraw(b.p ? b.p : "", b.n, cur, fs);
      } else if (home) { /* Home */
        cur = 0;
        prompt_redraw(b.p ? b.p : "", b.n, cur, fs);
      } else if (end_) { /* End */
        cur = b.n;
        prompt_redraw(b.p ? b.p : "", b.n, cur, fs);
      }
      /* any other sequence is dropped: an arrow key must never reach the line */
      continue;
    }
    if (c >= 0x20) { /* printable: insert at the caret */
      buf_insert(&b, cur, (char)c);
      cur++;
      prompt_redraw(b.p, b.n, cur, fs);
    }
  }

  paste_mode(0);
  tty_cooked();
  buf_free(&draft);
  if (*cap < b.n + 1) {
    free(*out);
    *out = malloc(b.n + 1);
    if (!*out) die("out of memory");
    *cap = b.n + 1;
  }
  memcpy(*out, b.p ? b.p : "", b.n + 1);
  ptrdiff_t len = (ptrdiff_t)b.n;
  buf_free(&b);
  return len;
}

/* ------------------------------------------------------------- /context */

/* One line of the context report. Renders the bar, then the predicted
   next-request cost scaled from the last request's measured cost by the size
   ratio (a blend of cached/fresh is baked into that rate), and the what-if
   for compacting now. All estimates carry "~": there is no tokenizer here. */
void context_report(const FooterStats *fs, int nmsgs, const CtxEvictPreview *pv) {
  long budget = ctx_budget_tokens();
  long ctx = fs->ptok ? fs->ptok : fs->ctx;
  buf b = {0};
  buf_adds(&b, C_DIM);

  /* headline: how full the context is, in tokens against the budget */
  buf_adds(&b, "context ");
  buf_adds(&b, C_RST);
  ctx_bar(&b, ctx); /* sets/clears its own colour, leaves C_DIM pending */
  buf_adds(&b, C_DIM);
  if (budget > 0) buf_addf(&b, " (%d%%)", (int)(100.0 * (double)ctx / budget));
  if (nmsgs) buf_addf(&b, "  %d messages", nmsgs);
  buf_addc(&b, '\n');

  if (!fs->ptok) {
    buf_adds(&b, "no request yet; the numbers appear after the first turn\n");
    buf_adds(&b, C_RST);
    fwrite(b.p, 1, b.n, stderr);
    fflush(stderr);
    buf_free(&b);
    return;
  }

  /* cache: the last request's hit rate and the dollars it actually cost */
  double ch = 100.0 * (double)fs->last_cached / (double)fs->ptok;
  buf_adds(&b, "last request ");
  buf_adds(&b, C_RST);
  buf_addf(&b, "%ld cached / %ld in  (%.0f%%)  $%.4f\n", fs->last_cached,
           fs->ptok, ch, fs->last_cost);

  /* next request: scale the last request's cost by the size ratio. If nothing
     changed since the last turn the ratio is 1 and this is the last cost. */
  buf_adds(&b, "next request ");
  buf_adds(&b, C_RST);
  buf_addf(&b, "~%ld in  ~$%.4f  (the last request's rate, same prefix)\n",
           ctx, fs->last_cost);

  /* what-if: compact now. Tokens scale with content bytes dropped. */
  if (pv && pv->turns > 0 && pv->total_bytes > 0) {
    double keep = 1.0 - (double)pv->dropped_bytes / (double)pv->total_bytes;
    long after = (long)((double)ctx * keep);
    double cost_after = fs->last_cost * ((double)after / (double)fs->ptok);
    double save = fs->last_cost - cost_after;
    buf_adds(&b, "compact now ");
    buf_adds(&b, C_RST);
    buf_addf(&b, "drop %d turn%s, %ld -> %ld (%.0f%%), ~$%.4f "
                 "(saves ~$%.4f)\n",
             pv->turns, pv->turns == 1 ? "" : "s", ctx, after,
             100.0 * (double)after / (double)budget, cost_after, save);
  } else {
    buf_adds(&b, "compact now ");
    buf_adds(&b, C_RST);
    buf_adds(&b, "nothing droppable\n");
  }

  buf_adds(&b, C_RST);
  fwrite(b.p, 1, b.n, stderr);
  fflush(stderr);
  buf_free(&b);
}
