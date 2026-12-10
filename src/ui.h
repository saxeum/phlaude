/* ui.h -- what the human sees between turns: the three-line footer, the
   prompt, the query history and the line editor. */
#ifndef CHAT_UI_H
#define CHAT_UI_H

#include <stddef.h>

#include "ctx.h"

/* Everything the footer reports, accumulated over the session. */
typedef struct {
  long in, out, reason, cached; /* session totals, summed over requests */
  long ctx, ptok;               /* last prompt size (ctx == ptok; kept named) */
  long last_cached;             /* cached tokens in the last request */
  double cost;                  /* USD, session total */
  double last_cost;             /* USD, the last request alone */
  double ttft, tok_s;           /* last turn */
  long turn_out;
  int cancelled;
  int reqs, calls;              /* this session's requests and tool runs */
  int evict_events;             /* whole turns dropped by eviction, session total */
} FooterStats;

/* The footer on its own lines (one-shot mode, piped stdin). */
void footer_put(const FooterStats *fs);

/* /context: the context bar against the budget, the last request's cache and
   cost, and a what-if for compacting now. pv is ctx_preview_evict()'s result
   for the current array (or NULL). */
void context_report(const FooterStats *fs, int nmsgs, const CtxEvictPreview *pv);

/* Prompt on the current row, footer underneath it. */
void draw_prompt(const FooterStats *fs);

/* Pinned status bar: reserve the bottom rows with a scroll region so the
   transcript scrolls above a footer that stays put, then refresh the footer
   in place. status_init() at session start, status_fini() at exit; status_refresh()
   after each request/tool run. No-ops unless the bar is pinned. */
void status_init(const FooterStats *fs);
void status_fini(void);
int status_pinned(void);

/* Rescan the repo state for the footer (a git fork). Call at an idle
   boundary, not on every redraw. */
void status_git_refresh(void);
void status_refresh(const FooterStats *fs);

/* The busy light: status_set_busy(1) at the start of a turn, (0) at the end;
   status_tick() advances and repaints the spinner while busy. Both no-op
   unless the bar is pinned (interactive), so piped/one-shot runs are unaffected. */
void status_set_busy(int busy);
void status_tick(void);

/* After Enter: wipe the prompt rows and reprint the line (NULL = it was
   empty). Keeps escape junk out of the transcript and redraws cleanly. */
void prompt_done(const char *text);

/* Read one line on a terminal: type, backspace, ^U, ^D, ^A/^E, the arrow
   keys (Left/Right move the caret, Up/Down walk earlier queries), Home/End.
   Returns the length, or -1 on EOF. */
ptrdiff_t read_line_ui(char **out, size_t *cap, const FooterStats *fs);

/* Strip escape sequences from a line read without the editor (piped stdin). */
void sanitize_line(char *s);

void hist_push(const char *line);
void hist_free(void);

#endif
