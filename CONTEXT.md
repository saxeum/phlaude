# Context hygiene: plan

Status: **implemented** (eviction, budget/hysteresis, 16 KB results); the
trace + `/context` follow-up lives in `TRACE.md`. Scope: `chat.c` (`trim_history`, the turn loop), `src/api.c`
(request building), `src/bash.c` (result budgets). No wire-format change.

## Why

Two costs grow with the conversation, and today both are paid on every
request:

1. **Prompt tokens.** Every turn re-sends the whole `g_msgs` array. Tool
   output is the bulk of it (`HIST_TOOL_BUDGET` = 256 KB ≈ 64k tokens), and
   it is re-sent on every tool iteration until it ages out.
2. **Prompt-cache misses.** The provider (DeepSeek via OpenRouter, and
   OpenRouter's own cache) matches a *prefix* of the message array. The
   footer already reports the hit rate as `CH%`. Anything that changes an
   earlier message invalidates the cache for everything after it.

`trim_history()` mutates already-sent messages in place: it rewrites the
oldest `tool` contents with `"[earlier output elided to keep the context
small]"`. Every elision edits a message the provider has already cached, so
the next request re-bills the full prompt from that point on. "Keep memory
small" is quietly fighting "keep latency and cost down".

There is also a one-line leak next to this code (see below) worth fixing in
the same pass.

## What the wire actually looks like (measured)

Dumped the request bodies from a scripted session (`CHAT_DUMP` scratch build).

- **The request array is already append-only in practice.** Each request's
  JSON is a byte-identical prefix-extension of the previous one; the only
  divergence is where the `messages` array closes to append new turns
  (`],"tools":[...`). Common-prefix share grows 44% -> 73% over four turns.
  So the *common* case does not churn the cache.
- **`trim_history()` only fires when tool output exceeds 256 KB total.** In a
  normal session it never runs. When it does (forced with an 8 KB budget),
  the prefix collapses from ~70% to 2-6%: the rewrite of an early tool
  result invalidates everything after it. So the cache-churn worry is real
  but *conditional* on the budget being crossed.
- **Fixed per-request overhead is ~1.6 KB:** system prompt 601 B + tool
  schema 998 B, re-sent on every request regardless of history.
- **The system prompt is conditionally sized.** It includes the web-search
  clause only when the `brave` helper and key are present, so enabling or
  disabling search changes the system message — the cache key — between
  sessions. Stable within a session, but worth knowing.

Net: the append-only property is already good; the wins are (a) never break
it when trimming, and (b) bound the tail.

## Goals

- **Append-only history for anything already sent.** A message, once in a
  request, is never rewritten in a later request — the cached prefix stays
  byte-identical.
- **Trimming drops whole turns, from the oldest end**, never edits what
  stays. A turn = the user/assistant messages plus the assistant
  `tool_calls` and the matching `tool` results, dropped or kept together so
  the array stays valid.
- **A small, predictable context ceiling**, expressed in tokens, not raw
  bytes, using the `prompt_tokens` the API already reports.
- **System prompt pinned.** `g_msgs[0]` is never dropped or edited (the
  stable prefix is what makes the cache hit at all).

## Non-goals

- No summarisation / `/compact` model call in this pass (noted as a future
  hook; the drop policy below is the prerequisite).
- No change to the request schema or the one-tool contract.
- No tokenizer; we use the provider's own `prompt_tokens`.

## Design

### Invariant: history is append-only

`push_msg()` appends; nothing rewrites an existing message's `content` after
it has been sent. The two current violators:

- `trim_history()` rewriting tool content (the elision string) — removed.
- the interrupted-turn path appending `"\n[interrupted by user]"` — that
  happens to a message that is *new in this turn*, so it is safe; leave it,
  but note it.

### Trimming = dropping rounds, not editing bytes

Replace the byte-budget elision with round-aware eviction:

- Walk `g_msgs` and cut **turn boundaries** (a new user message starts a
  turn; an assistant `tool_calls` message binds to the `tool` messages that
  follow it).
- While over budget, drop the **oldest** turn whole (user + assistant +
  its tool calls + its tool results) — never a partial turn, or the request
  is malformed (a `tool` message whose `tool_call_id` has no matching
  `tool_calls`, or vice-versa).
- Keep `g_msgs[0]` (system) and **always keep the most recent N turns**
  (say 2) intact regardless of budget, so the model can still reason about
  what it just did.

Because the retained prefix is a byte-identical suffix of the previous
request, the cache matches everything up to the first dropped message.

### Two budgets: soft and hard

- **Soft (per-result):** lower `MAX_RESULT` from 64 KB to ~16 KB and
  `HEAD_LINES`/`TAIL_LINES` stay 400. A single `find /` should not be able
  to eat a quarter of the budget. Keep the log file as the escape hatch
  (already in the result text).
- **Hard (per-conversation, tokens):** a `CTX_BUDGET` in tokens (default
  ~128k, the model's window minus output room). After each response, read
  `st->ptok` (the actual prompt size) and drop oldest turns until under it.
  Token truth beats byte guesses.

Config: read `CHAT_CTX_TOKENS` from the env with the constant as default, so
it can be tuned without a rebuild.

### Where it lives

`trim_history()` becomes `evict_to_budget()`:

```
keep g_msgs[0]
find turn starts (indices of "user" messages)
while prompt_tokens > CTX_BUDGET and turns_droppable > MIN_KEEP:
    drop the oldest whole turn (memmove the array left)
```

Dropping a turn is `msg_free()` on each message in it then `memmove`;
reuse the existing `msg_free`.

## The leak (fix now, independent of the above)

`run_tool_turn()` in `chat.c` only calls `bash_args_free(&a)` on the
success branch. When the model sends arguments with no `command` (or
malformed JSON), `parse_bash_args()` still allocates `description`, and the
error branch leaks it. ASAN-confirmed:

```
SUMMARY: AddressSanitizer: 4096 byte(s) leaked in 1 allocation(s).
    #1 buf_reserve  src/util.c:26   <- the description buffer
```

Fix: initialise `BashArgs a = {0};` and call `bash_args_free(&a)`
unconditionally after the branch. (`parse_bash_args` already zeroes `a`
itself, but initialising at the declaration documents the contract and
covers the `!decoded.p` path where it is never called.)

Regression: build `tests/test.c` with `-fsanitize=address` in `make test`
(or a new `make test-asan`) and drive the args path with a description-only
object; ASAN turns the current silent leak into a failure.

Minor, same file: `src/tty.c` re-declares `static int g_cbreak;` and
`static struct termios g_tio;` at lines 18-19 and 66-67. Legal but
redundant; delete the second pair.

## Steps

1. Leak fix + `BashArgs a = {0}` + unconditional free. (small, ship alone)
2. `src/tty.c`: drop the duplicate statics.
3. `evict_to_budget()` replacing `trim_history()`: round-aware drop, pinned
   system prompt, `MIN_KEEP` recent turns. Unit-test the eviction on a
   hand-built `g_msgs` (no tty/network needed).
4. Token budget: plumb `st->ptok` into the eviction decision; env override.
5. Lower `MAX_RESULT` to 16 KB; verify a huge output still round-trips the
   head/tail and the log path.
6. `make test-asan` target; run the suite under ASAN/UBSAN.

## Testing

- Offline unit test: build a `g_msgs` with 3 turns, tiny budget, assert the
  oldest turn (and its tool results) is gone and the system prompt and newest
  turn survive; assert `tool_call_id`/`tool_calls` pairing holds.
- Re-run the ASAN suite; expect 0 leaks.
- Live check: two-turn session, confirm `CH%` stays high across turns
  (cache hit) after the change, where today a trim would reset it.

## Open questions

- Exact `CTX_BUDGET` default and `MIN_KEEP` (2 turns? 1 round?).
- Do we ever want a summary message in place of dropped turns? (future
  `/compact`; out of scope here.)
- Does OpenRouter's cache key on the system prompt alone or the whole
  prefix? Affects whether trimming the tail is enough.


## Update: the CH% mystery is provider routing (fixed)

The low `CH%` was not the harness churning the cache. It was OpenRouter's
default **auto-routing**.

OpenRouter serves `deepseek/deepseek-v4.1-flash` from **33 upstream
providers** (DeepInfra, Fireworks, Wafer, Together, ...; no native DeepSeek
endpoint). Prompt caching is **per-backend**: the cache only hits when the
*same* provider handles consecutive requests. phlaude sent no `provider`
object, so OpenRouter load-balanced across backends and the cache missed.

Measured, same long prompt (`cached_tokens` from the response):

| routing | providers seen | cache hit |
|---|---|---|
| auto (old) | Fireworks, DeepInfra, Wafer | 0, 1920, 1920, 1914, **0** |
| pinned `order:[DeepInfra,...]` | DeepInfra every time | 1920, 1920, 1920 (~94%) |

Two byte-identical requests went to two different providers, both
`cached_tokens: 0`.

Note: cache also needs a **minimum prefix** — a very short prompt (42 tokens)
reports 0 even pinned; ~2k tokens hits ~94%. So early-turn `CH%` is low
simply because there is little prefix yet to cache.

**Fix (`src/api.c`, `providers_json()`):** send
`"provider":{"order":[...],"allow_fallbacks":true}` pinning a priority list
(`DEFAULT_PROVIDERS` in `src/api.h`, overridable with `$CHAT_PROVIDERS`,
empty string = auto). `allow_fallbacks` stays true so a down/over-capacity
provider fails over instead of erroring; a rare fallback costs one cold
cache, which is worth the resilience.

In a 5-turn session `CH%` now climbs 36 -> 62 -> 73 -> 79 -> 82% instead of
stalling at 30-48%.

### `CH%` line in the footer

The `CH%` shown is `cached_tokens / prompt_tokens` from the provider's own
usage block, so it is the real hit rate. With the pin it approaches 100% as
the prefix grows; the ceiling is the first-turn cold miss.
