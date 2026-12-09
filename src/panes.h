/* panes.h -- experimental: mirror the model's reasoning and the tool's live
   output into two extra Herdr panes, split off beside this one.

   Off by default; enable with --panes. When active, chat keeps the transcript
   (its prompt, the footer, the answer) in this pane, streams decoded reasoning
   to a top-right pane and live command output to a bottom-right pane, both via
   `cat` reading a FIFO that chat writes. Nothing here is terminal-specific: if
   Herdr is not driving a pane, panes_init() quietly declines. */
#ifndef CHAT_PANES_H
#define CHAT_PANES_H

#include <stddef.h>

/* Split off the panes and start the readers. Returns 1 if they are up. */
int panes_init(void);

/* Tear the panes down (registered with atexit by the caller). */
void panes_close(void);

/* 1 while the panes are up: reasoning and tool output are routed to them. */
int panes_active(void);

void panes_tool(const char *s, size_t n);
void panes_think(const char *s, size_t n);

/* Pull "pane_id":"..." out of a `herdr pane split/current` reply. 0 on
   success, -1 if the reply carries no id. Exposed for tests. */
int herdr_parse_pane_id(const char *json, char *out, size_t cap);

#endif
