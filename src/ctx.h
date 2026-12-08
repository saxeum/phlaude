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

/* Drop whole turns from the oldest end until prompt_tokens fits budget, or only
   min_keep turns remain. Returns the new message count (<= n); the array is
   compacted in place, so the caller must use the return value. */
int evict_to_budget(Msg *msgs, int n, long prompt_tokens, long budget,
                    int min_keep);

/* Parse a token budget from s: a positive decimal integer wins, anything else
   (NULL, empty, non-numeric, <= 0) falls back to def. Split out so it is unit-
   testable without touching the environment. */
long ctx_parse_tokens(const char *s, long def);

/* The conversation token budget: $CHAT_CTX_TOKENS if set and valid, else
   CTX_BUDGET_TOKENS. Resolved once and cached. */
long ctx_budget_tokens(void);

#endif
