# phlaude-code

A CLI chat agent in C. One model via OpenRouter, the `bash` tool plus a
`herdr` tool for driving a Herdr session, streaming SSE, an evicting context
window, and a keyboard-first terminal UI.

`chat` is small on purpose: one transcript, two tools (`bash`, and `herdr`
when a Herdr wraps it), no permission checks.
Commands the model sends run immediately as you, so treat it as a sharp knife.

The feature this repo is really about is the **Herdr pane view** (`--panes`) —
see [below](#the-herdr-pane-view---panes).

## Bootstrap

The program reads the key from the environment first, then falls back to
`~/.env`:

```
OPENROUTER_API_KEY   your OpenRouter key      (env, or ~/.env)
BRAVE_API_KEY        optional, for web search (tools/brave, env or ~/.env)
CHAT_MODEL           OpenRouter model id to use
CHAT_MODEL_NAME      short label for the footer (defaults to the model id)
```

`tools/brave` shells out to Brave Search; `chat` finds it on `PATH`.

## Build

Needs a C compiler, `libcurl`, `ncursesw` (terminfo only — the transcript is
chat's own), and `pkg-config`.

```bash
make            # build ./chat
make native     # -march=native, faster on this CPU family only
make debug      # ASAN/UBSAN build as ./chat-debug
```

## Usage

```bash
chat                     # interactive session
chat "summarise src/ui.c"   # one-shot
chat -- -h               # pass "-h" to the model, not the CLI

CHAT_MODEL=anthropic/claude-3.5 chat   # run a different model
```

`CHAT_MODEL` picks any OpenRouter model id. The provider pin (below) targets a
specific model's upstreams; when you switch models, set `CHAT_PROVIDERS` to
upstreams that serve it (or to empty for OpenRouter's auto-routing).

| Flag | Does |
| ---- | ---- |
| `-q`, `--quiet` | no live thinking/tool echo |
| `--panes` | reasoning and tool output in Herdr panes (see below) |
| `--resume ID` | reuse a session id (also `$CHAT_SESSION_ID`) |
| `--no-agent` | do not self-report to Herdr |
| `-v`, `--dump` | print the request head (system prompt, tools) and exit |
| `-n N` | with `-v`: messages to show (default 3) |
| `--` | end of options; the rest is the prompt |

ESC interrupts a turn and returns to the prompt; Up/Down walk earlier queries.
Each turn ends with a footer reporting tokens, cache hit rate, cost, context and
speed. A spinner leads the footer's folder line and lights while a turn is
working — streaming or running a tool — resting on a dim dot when idle.

## Why it's fast

Speed here is mostly about *not doing work*, not about doing it in C.

- **The prompt is append-only, so the cache always hits.** Every turn re-sends
  the whole message array, but chat never rewrites a message it has already
  sent — history only grows at the end (see [context control](#how-context-control-works)).
  A byte-identical prefix is exactly what a prompt cache keys on, so the provider
  re-uses the computation instead of re-reading the conversation.
- **The upstream provider is pinned.** OpenRouter serves a model from many
  backends, and prompt caching is *per backend* — auto-routing sends two
  identical requests to two machines, so both miss. chat sends a
  `provider.order` (default `Together,BaseTen,CoreWeave,DeepInfra`,
  overridable with `$CHAT_PROVIDERS`) and the same backend handles the prefix
  every time. Measured hit rate climbs 36 → 62 → 73 → 79 → 82% over five turns
  instead of stalling near 0. `allow_fallbacks` stays on, so a down provider
  fails over (paying one cold cache) rather than erroring.
- **Tool results are bounded, not dumped.** A single message keeps 16 KB
  (`MAX_RESULT`, head + tail) and the full output goes to a log file you can
  `tail`. One `find /` cannot inflate the prefix and slow every later turn.
- **Connection reuse and HTTP/2.** One long-lived `curl` handle with
  `TCP_KEEPALIVE`, `HTTP/2`, and `TCP_FASTOPEN` — no new handshake per request.
- **No tokenizer in the loop.** Token counts come from the provider's own
  `usage` block, so eviction is decided on the real billed `prompt_tokens`
  without shipping a model tokenizer.
- **The footer tells the truth every turn** — `tok/s`, first-token lag (`ttft`),
  `CH%`, and dollars are all read from the response, via `src/api.c` and
  written to `~/.chat/sessions/*.jsonl` (`$CHAT_TRACE_DIR`) so a session can be
  replayed.

## Inspecting the request (`-v`, `/head`)

`chat -v` prints the exact prefix the model is sent — the model id, the
provider pin, the system prompt and the opening exchange — followed by the tool
schema, then exits without sending anything or needing a key. It is
pretty-printed JSON, so it pipes straight to `jq`:

```bash
chat -v | jq -r '.messages[0].content'      # the system prompt alone
chat -v -n 5 | less                          # cap the messages shown (default 3)
```

`/head` prints the same thing from inside a session, when the GET to the head
of the live conversation is what you want. The messages are capped at `-n N`
(default 3: the system prompt plus the first full user/assistant exchange); the
tool schema always prints in full. Nothing is sent, no session is opened, and
no agent is reported.

The dump is built from the same serializer as the wire request (`api.c`'s
`msg_json`/`request_prologue`, shared by `stream_request` and `request_dump`),
so what `-v` shows is byte-for-byte what would go on the wire — the check you
want when the thing under the microscope is the exact system prompt, the tool
definitions, or (once they land) the skills folded into the prefix.

## How context control works

The context window is a **token budget with a hysteresis band**, and eviction
never edits a message — it drops **whole turns from the oldest end**.

- **Budget, in tokens.** `CTX_BUDGET_TOKENS` defaults to 128k
  (the model window minus room for the reply). Override with
  `$CHAT_CTX_TOKENS`. After each response, chat reads the real
  `prompt_tokens` the provider billed and trims if it is over.
- **Watermark, so it doesn't thrash.** Trimming to exactly the ceiling would
  re-enter eviction on the very next turn. Instead it evicts down to a
  low-water mark (`$CHAT_CTX_WATERMARK`, a percent of the budget, default
  **70%**), so one eviction buys many turns of headroom.
- **Whole turns only.** A *turn* is a user message plus everything up to the
  next user message (assistant replies, their `tool_calls`, and the matching
  `tool` results). Eviction drops the oldest turn **whole** — never a partial
  one — so a `tool_call_id` never loses its `tool_calls` counterpart and the
  request stays valid.
- **The system prompt is pinned** (`g_msgs[0]` is never dropped or edited): it
  is the stable prefix the cache needs to hit at all. The newest `CTX_MIN_KEEP`
  turns (**2**) always survive, so the model can still see what it just did.
- **The invariant is append-only.** Because what stays is a byte-identical
  suffix of the previous request, the cache matches everything up to the first
  dropped turn — dropping the tail is the only thing that invalidates it.

Type `/context` any time to see the budget bar, the last request's true cache
hit and cost, and a what-if for compacting now. `/reset` clears history.
`CONTEXT.md` has the full design and the measurements.


## Project instructions (`AGENTS.md`)

At startup chat folds the `AGENTS.md` files that apply to the working
directory into the pinned system prompt, the way other coding agents do, so
repo conventions do not have to be repeated in every prompt.

- **What is read.** `~/.config/phlaude/AGENTS.md` (global, if present) first,
  then `AGENTS.md` in each directory from the repository root down to the
  working directory. Globals read first, most specific rules last. In any
  directory, `AGENTS.override.md` wins over `AGENTS.md`.
- **Once, and pinned.** The files are read once at startup and appended to
  `g_msgs[0]`, so the system message stays byte-identical for the session and
  the prompt cache still hits. Long sessions pay for the instructions once,
  across the cached prefix.
- **Bounded.** The combined text is capped (`$CHAT_AGENTS_MAX` bytes, default
  **32 KB**); nothing past the cap is appended. `$CHAT_NO_AGENTS=1` disables
  the whole thing and is handy for a reproducible baseline.
- **Visible.** A one-line `[N project instruction files loaded]` notice prints
  when files are folded in (suppressed by `-q`).

The discovery and budget logic live in `src/context.c`, covered by
`tests/test.c` (`test_context_find`, `test_context_append`).


## Reporting to Herdr as an agent

Inside a Herdr pane, `chat` reports itself as an agent named `phlaude`, so it
shows up in `herdr agent list` and the Agent sidebar with an `idle` /
`working` / `blocked` state, and comes back in the same pane (same session)
after a Herdr server restart.

The report rides whichever Herdr wraps us (see `src/backend.c`):

- **the Herdr CLI** shells out to `herdr pane report-agent` /
  `report-agent-session` / `release-agent`, fire-and-forget in a detached
  child so a report never stalls a turn;
- **the native desktop app** writes the OSC 7501 program-status sequence (and,
  when the terminal hands us a token, OSC 7577 with the resume command)
  straight to the tty.

It is best effort: outside Herdr it is a no-op, and a failed report is
ignored. `session_open()` mints a session id per run (CSPRNG, 32 hex chars)
and records it under `~/.chat/sessions/` so the resume command can reopen it.
`--no-agent` turns the reporting off; a Herdr restart resumes the pane by
running `chat --resume <id>` (the CLI needs `chat` on `PATH`, the app accepts
this executable's absolute path).

## The herdr tool

`chat` advertises two tools, not one. Alongside `bash` there is `herdr`, a thin
front end to [Herdr](https://github.com/herdrdev/herdr) for driving panes,
terminals and agents in a running session.

Two products share the name *Herdr*, and the tool drives whichever one wraps
this agent (detected from the environment, never by probing `PATH` — both can
be installed at once):

- **the Herdr CLI** (`herdr`) stamps `HERDR_ENV`/`HERDR_PANE_ID` into its panes.
  The tool runs `herdr <command>`:
  ```
  {"command": "pane list"}
  {"command": "pane read w1:p2 --lines 50"}
  {"command": "pane run w1:p2 \"npm test\""}
  {"command": "agent prompt reviewer \"review this change\""}
  ```
- **the native desktop app** (`herdr-app` + `herdr-core`/`hc`) stamps
  `HC_TERMINAL_ID`/`HC_TERMINAL_SOCKET` into its terminals. The tool routes per
  call: a window command (`space.`, `tab.`, `pane.`, `agent.`, `layout.`,
  `mod.`, `app.`, `terminal.`, `window.`) runs `herdr-app do <command>`;
  anything else (`ls`, `run`, `read`, `send`, `wait`, …) runs `hc <command>`:
  ```
  {"command": "space.new --name api --folder /srv/api"}
  {"command": "pane.split --direction right"}
  {"command": "run --bg claude"}
  {"command": "send t3j \"run the tests\""}
  ```

Why its own tool and not just an `herdr` on `PATH` the `bash` tool can call?
The lesson from `brave`: a capability the model only meets as prose ("a `brave`
helper is on `PATH`") gets forgotten — it flails in thinking instead of reaching
for it. A tool-schema entry is sampled every turn, so the model *sees* `herdr`
and picks it. The system prompt backs this up with one line, and its wording
(and the tool's own description) changes with the backend.

The implementation is deliberately dumb and stays out of the quoting business:
the `command` string is split into an argument vector (double quotes group a
phrase; a backslash escapes) and handed to `execvp`, so text bound for a pane
or terminal is never re-parsed by a shell. A bare `pane <cmd>` is completed to
`pane run <cmd>`, so a model that thinks in bash still runs its command in the
pane instead of being rejected. Both tools share one runner (`run_program`), so
the log, head/tail cap, ESC interrupt and `async_after_ms` backgrounding behave
identically.

The tool is advertised only when a Herdr actually wraps the agent
(`backend() != BK_NONE`); run standalone, `chat` shows just `bash`. When
`execvp` cannot find the program, the tool simply returns an error to the
model.

## The Herdr pane view (`--panes`)

A long `find /` or a slow build scrolls the conversation away, and a streaming
chain-of-thought makes it worse. `--panes` moves both out of the transcript and
into two extra panes beside it, so **the thing you care about — the conversation
and your prompt — never moves:**

```
+---------------------+----------------+
|                     |  reasoning     |   src/panes.c
|   conversation      |  (grey italic) |
|   prompt + footer   +----------------+
|   + answer          |  tool output   |
|                     |  (live)        |
+---------------------+----------------+
```

Off unless asked for, and a no-op outside [Herdr](https://github.com/herdrdev/herdr).

### Why it's cool

- **Nothing gets scrolled away.** The transcript holds only the answer; the
  noisy streams (reasoning, live command output) live in panes that are allowed
  to scroll. A ten-minute build no longer buries the last prompt.
- **Reasoning is watchable without polluting the answer.** Decoded thinking
  lands in the top-right pane in grey italic — you can follow *why* the model is
  doing something, then look away and read only the transcript when it matters.
- **Live tool output, as it happens.** Command output streams to the bottom-right
  pane in real time via a FIFO, so a slow command shows progress instead of
  appearing to hang.
- **It doesn't fight the terminal.** Reasoning and tool output are the *only*
  things routed away. The conversation pane keeps its own layout, the pinned
  footer stays put, and because nothing rewrites the transcript, native search,
  copy, `script`, and piping all keep working.
- **The keyboard is never handed away.** Up/Down recall history, Left/Right /
  Home/End (and `^A`/`^E`) move a real caret, ESC interrupts a running command,
  `^C` cancels — all the same editor as the non-pane prompt, so the pane view is
  not a special case.
- **It's just a FIFO and `cat`.** No terminal gymnastics. Each side pane runs
  `/bin/cat` on a FIFO that `chat` writes (the absolute path dodges a shadowing
  `cat` alias). Kept honest by `make test-pty`, which drives the real binary on a
  pty and fails if history or the caret regress.

### How it works

Each pane runs a shell `cat` reading a FIFO; `chat` holds the write end.

- Reasoning is decoded in `api.c` (`show_reasoning`) and written to the top pane
  instead of being drawn inline.
- Live command output is written to the bottom pane by the echo filter in
  `bash.c` (`echo_filtered`), replacing the terminal echo.
- The split is made from the *original* pane id (`herdr pane split --pane <id>`,
  which leaves focus in the conversation pane); the panes are labelled
  `chat: reasoning` and `chat: tool` so a stray one is identifiable.
- Teardown (an `atexit` handler, `panes_close`) closes both FIFO write ends
  **before** closing the panes, so the `cat`s see EOF and exit and a pane whose
  reader is mid-`close` cannot leak past its window. Stale FIFOs live in
  `/tmp/chat-panes-<pid>.<think|tool>`.

`PANES.md` has the full design notes.

## Tests

```bash
make test       # unit suite (tests/test.c)
make test-asan  # the same suite under ASAN/UBSAN
make test-pty   # drive the real binary on a pty (Up/Down history, caret)
```

## Layout

| Path | Job |
| ---- | --- |
| `chat.c` | the program: CLI, conversation, turn loop, session |
| `src/api.c` | wire types, request building, SSE parsing, usage and cost |
| `src/bash.c` | the `bash` tool: run it, log it, hand back head and tail |
| `src/herdr.c` | the `herdr` tool: split cmd into argv, execvp the backend |
| `src/backend.c` | which Herdr wraps us: CLI, native desktop app, or none |
| `src/agent.c` | self-report to Herdr: OSC 7501/7577, or `herdr pane report-agent` |
| `src/session.c` | the session id: mint, validate, persist under `~/.chat/sessions` |
| `src/sha256.c` | SHA-256, for the OSC 7577 resume-report MAC |
| `src/ctx.c` | context eviction under a token budget |
| `src/ui.c`, `src/tty.c` | footer, prompt, history, line editor, styling |
| `src/panes.c` | the Herdr pane view |
| `tests/` | unit, asan and pty suites |
| `tools/brave` | small Brave Search client the tool can call |

## License

MIT. See [LICENSE](LICENSE).
