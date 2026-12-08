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

int evict_to_budget(Msg *msgs, int n, long prompt_tokens, long budget,
                    int min_keep) {
  if (n <= 0 || prompt_tokens <= budget) return n;

  int turns = 0;
  for (int i = 0; i < n; i++)
    if (!strcmp(msgs[i].role, "user")) turns++;

  long total_bytes = content_bytes(msgs, 0, n);
  long remaining = prompt_tokens;

  while (remaining > budget && turns > min_keep) {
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
