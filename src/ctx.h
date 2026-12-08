/* ctx.h -- conversation eviction: keep the context under a token budget by
   dropping whole turns from the oldest end.

   History is append-only: a message that has been sent in a request is never
   rewritten afterwards, so the provider's cached prefix stays byte-identical.
   When the context must shrink, we drop the oldest *whole* turn (a user
   message and everything up to the next user message: assistant replies, its
   tool_calls, and the matching tool results), never a partial one. g_msgs[0]
   (the system prompt) is pinned, and the newest MIN_KEEP turns always stay. */
#ifndef CHAT_CTX_H
#define CHAT_CTX_H

#include "api.h"

/* Default conversation ceiling in prompt tokens (~model window minus output
   room) and the number of newest turns kept regardless of budget. */
#define CTX_BUDGET_TOKENS (128 * 1024)
#define CTX_MIN_KEEP 2

/* Hysteresis: evict down to this fraction of the budget, not exactly to it.
   Dropping to the ceiling would re-enter eviction on the very next turn and
   rebuild the prompt from scratch every time; dropping to a watermark below
   it amortises the loss over many turns of growth. $CHAT_CTX_WATERMARK is the
   target as a percentage (1..100), default below. */
#define CTX_WATERMARK_PCT 70

/* Drop whole turns from the oldest end until prompt_tokens fits budget, or only
   min_keep turns remain. Returns the new message count (<= n); the array is
   compacted in place, so the caller must use the return value. */
int evict_to_budget(Msg *msgs, int n, long prompt_tokens, long high,
                    long low, int min_keep);

/* Parse a token budget from s: a positive decimal integer wins, anything else
   (NULL, empty, non-numeric, <= 0) falls back to def. Split out so it is unit-
   testable without touching the environment. */
long ctx_parse_tokens(const char *s, long def);

/* The conversation token budget: $CHAT_CTX_TOKENS if set and valid, else
   CTX_BUDGET_TOKENS. Resolved once and cached. */
long ctx_budget_tokens(void);

/* The low-water mark below the budget: eviction, once triggered at the
   budget, drops (whole turns) until prompt_tokens reaches this. Never above
   the budget; never below 1. $CHAT_CTX_WATERMARK (percent of budget) wins if
   valid, else CTX_WATERMARK_PCT. A percentage-to-token conversion has no
   environment of its own, so it is a pure function, unit-testable. */
long ctx_watermark_tokens(long budget, long pct);
long ctx_watermark(void);


/* A compaction's shape, computed without mutating the array: how many whole
   turns eviction would drop now, and the content bytes they carry (vs the
   whole array). Used by /context's what-if; the drop policy itself lives in
   evict_to_budget(). */
typedef struct {
  int turns;        /* turns that would be dropped */
  long dropped_bytes; /* content bytes in those turns */
  long total_bytes;   /* content bytes in the whole array */
} CtxEvictPreview;

CtxEvictPreview ctx_preview_evict(const Msg *msgs, int n, long prompt_tokens,
                                  long high, long low, int min_keep);

#endif
