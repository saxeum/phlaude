# Session traces and `/context`

Plan A's last two items: **record first** (a session trace), then **show it**
(`/context`). Together they turn "when do we compact?" from a vibe into a
number you can replay.

## The trace

One JSONL record per request, written before the stream is consumed:
`~/.chat/sessions/<pid>-<epoch>.jsonl` (`$CHAT_TRACE_DIR` overrides;
empty disables). Append-only, flushed after every line, so a crash keeps the
turns before it.

```
{"kind":"request","turn":1,"iter":1,"ptok":612,"cached":512,"ctok":56,
 "rtok":0,"cost":0.00010027,"ttft":0.435,"tok_s":1271.83,"nmsgs":2,
 "dropped":0,"tools":1}
```

| field | meaning |
|---|---|
| `kind` | `"request"` today; reserved for future records |
| `turn` | 1-based user turn |
| `iter` | tool iteration within the turn (1 = the first request) |
| `ptok` | prompt tokens the provider billed |
| `cached` | of `ptok`, how many hit the prompt cache |
| `ctok` / `rtok` | completion and reasoning tokens |
| `cost` | USD as reported for that request |
| `ttft` | first-token lag, seconds |
| `tok_s` | generation speed (`0` when too short to judge) |
| `nmsgs` | messages in the request array |
| `dropped` | whole turns eviction dropped before this request |
| `tools` | tool calls this request issued |

`trace_rec()` is pure (writes a line), and `trace_dir()`/`trace_path()` are
pure, so the format and the naming are unit-tested with no socket or tty.
`trace_active()`/`trace_name()` expose state; `trace_begin()`/`trace_close()`
bracket the session.

Why record: `dropped` and `nmsgs` beside `cached` and `cost` let you **replay a
compaction policy offline**. Sum `cost` and `ptok` across checks of a session,
plot `cached/ptok` turn by turn, and you can see exactly which turn broke the
cache and what it cost — the thing §1.5 of `WORKSPACE.md` asks for.

A quick look at the last session:

```
jq -r '[.turn,.iter,.ptok,.cached,(.cached/.ptok*100|floor),.cost] | @tsv' \
  ~/.chat/sessions/*.jsonl | column -t
```

## `/context`

```
context [·····███····] 62k/131k (47%)  9 messages
last request 51k cached / 62k in  (82%)  $0.0061
next request ~62k in  ~$0.0061  (the last request's rate, same prefix)
compact now drop 2 turns, 62k -> 41k (31%), ~$0.0040 (saves ~$0.0021)
```

- The bar is `ctx_bar()` from the footer: fill against the **budget**, the
  low-water mark drawn as a hairline, green/amber/red.
- "last request" is the real measured `cached/ptok` and the dollars that
  request cost.
- "next request" predicts from the last request's own blended rate rather than
  a guessed price table, so it stays correct across providers and models.
- "compact now" is the **what-if**: `ctx_preview_evict()` computes how many
  whole turns eviction *would* drop now and the content bytes they carry,
  without touching the array. Tokens, and therefore the cost, scale from those
  bytes. Estimates carry `~`; there is no tokenizer here.

The what-if matters because it is the decision rule from `WORKSPACE.md` made
visible: you see the reclaim and the dollar delta **before** paying the cache
miss a compaction costs.

## What changed

- `src/trace.{c,h}` — the trace (new).
- `src/ctx.{c,h}` — `ctx_preview_evict()`, the non-mutating what-if.
- `src/ui.{c,h}` — `context_report()`; `FooterStats.last_cost`.
- `chat.c` — trace lifecycle, `g_turn`/`g_iter`, per-request `trace_write()`,
  and the `/context` command.
- `src/panes.c` — `--panes` debug `fprintf`s removed.

Tests: `ctx_preview_evict` (non-mutating, agrees with eviction, empty when
under budget), `trace_dir`/`trace_path`, and `trace_rec` round-trip. Green
under `make test` and `make test-asan`.
