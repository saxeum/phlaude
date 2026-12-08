/* ctx.c -- round-aware eviction. See ctx.h for the invariant. */
#include "ctx.h"

#include <stdlib.h>
#include <string.h>

/* Index of the first "user" message at or after i, or n if there is none.
   User messages are the turn boundaries: an assistant message with tool_calls
   and the tool results that follow it belong to the turn the preceding user
   message opened, so cutting here keeps tool_call_id/tool_calls paired. */
static int next_turn_start(Msg *msgs, int n, int i) {
  for (; i < n; i++)
    if (!strcmp(msgs[i].role, "user")) return i;
  return n;
}

/* Bytes of conversation content in msgs[lo,hi), used only to apportion the
   measured prompt_tokens across dropped turns. */
static long content_bytes(Msg *msgs, int lo, int hi) {
  long b = 0;
  for (int i = lo; i < hi; i++) {
    if (msgs[i].content) b += (long)strlen(msgs[i].content);
    for (int k = 0; k < msgs[i].ntc; k++) b += (long)msgs[i].tcs[k].args.n;
  }
  return b;
}

int evict_to_budget(Msg *msgs, int n, long prompt_tokens, long high,
                    long low, int min_keep) {
  if (n <= 0 || prompt_tokens <= high) return n;
  if (low > high) low = high; /* watermark never sits above the ceiling */

  int turns = 0;
  for (int i = 0; i < n; i++)
    if (!strcmp(msgs[i].role, "user")) turns++;

  long total_bytes = content_bytes(msgs, 0, n);
  long remaining = prompt_tokens;

  /* Drop whole turns until we reach the low-water mark, so the next turn
     starts with headroom instead of tripping the ceiling again immediately. */
  while (remaining > low && turns > min_keep) {
    int start = next_turn_start(msgs, n, 1); /* never drop g_msgs[0] */
    if (start >= n) break;                   /* nothing droppable */
    int end = next_turn_start(msgs, n, start + 1);

    /* Attribute this turn's share of the measured prompt to what we drop, so
       the loop makes monotonic progress without a tokenizer. */
    long tb = content_bytes(msgs, start, end);
    if (total_bytes > 0 && tb > 0)
      remaining -= (long)((double)prompt_tokens * tb / total_bytes);
    if (tb <= 0) remaining--; /* guarantee progress on empty turns */
    total_bytes -= tb;

    for (int i = start; i < end; i++) msg_free(&msgs[i]);
    memmove(&msgs[start], &msgs[end], (size_t)(n - end) * sizeof *msgs);
    n -= end - start;
    turns--;
  }
  return n;
}

long ctx_parse_tokens(const char *s, long def) {
  if (!s || !*s) return def;
  char *end = NULL;
  long v = strtol(s, &end, 10);
  if (end == s || *end || v <= 0) return def;
  return v;
}

long ctx_budget_tokens(void) {
  static int cached;
  static long val;
  if (!cached) {
    val = ctx_parse_tokens(getenv("CHAT_CTX_TOKENS"), CTX_BUDGET_TOKENS);
    cached = 1;
  }
  return val;
}

long ctx_watermark_tokens(long budget, long pct) {
  if (budget <= 0) return budget;
  if (pct < 1) pct = 1;
  if (pct > 100) pct = 100;
  long w = budget / 100 * pct + (budget % 100) * pct / 100;
  if (w < 1) w = 1;
  return w;
}

long ctx_watermark(void) {
  static int cached;
  static long val;
  if (!cached) {
    long budget = ctx_budget_tokens();
    const char *s = getenv("CHAT_CTX_WATERMARK");
    long pct = ctx_parse_tokens(s, CTX_WATERMARK_PCT);
    val = ctx_watermark_tokens(budget, pct);
    cached = 1;
  }
  return val;
}

CtxEvictPreview ctx_preview_evict(const Msg *msgs, int n, long prompt_tokens,
                                  long high, long low, int min_keep) {
  CtxEvictPreview p = {0};
  if (n <= 0) return p;
  if (low > high) low = high;
  p.total_bytes = content_bytes((Msg *)msgs, 0, n);

  /* Turn boundaries are the "user" messages; eviction drops [u0,u1),
     [u1,u2), ... from the oldest end, never touching msgs[0]. Walk the
     boundaries against a non-mutating copy of the numbering: no pointer
     shift, no double counting. */
  int turns = 0;
  for (int i = 0; i < n; i++)
    if (!strcmp(msgs[i].role, "user")) turns++;

  long total = p.total_bytes, remaining = prompt_tokens;
  int start = next_turn_start((Msg *)msgs, n, 1); /* first droppable turn */
  while (remaining > low && turns > min_keep && start < n) {
    int end = next_turn_start((Msg *)msgs, n, start + 1);
    long tb = content_bytes((Msg *)msgs, start, end);
    if (total > 0 && tb > 0)
      remaining -= (long)((double)prompt_tokens * tb / total);
    if (tb <= 0) remaining--;
    total -= tb;
    p.dropped_bytes += tb;
    p.turns++;
    turns--;
    start = end; /* the next turn now begins where this one ended */
  }
  return p;
}
