# phlaude

A CLI chat agent in C. One model (DeepSeek via OpenRouter), one tool (bash),
streaming SSE, an evicting context window, and a keyboard-first terminal UI.

`chat` is small on purpose: one transcript, one tool, no permission checks.
Commands the model sends run immediately as you, so treat it as a sharp knife.

The feature this repo is really about is the **Herdr pane view** (`--panes`) —
see [below](#the-herdr-pane-view---panes).

## Bootstrap

The program reads the key from the environment first, then falls back to
`~/.env`:

```
OPENROUTER_API_KEY   your OpenRouter key      (env, or ~/.env)
BRAVE_API_KEY        optional, for web search (tools/brave, env or ~/.env)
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
```

| Flag | Does |
| ---- | ---- |
| `-q`, `--quiet` | no live thinking/tool echo |
| `--panes` | reasoning and tool output in Herdr panes (see below) |
| `--` | end of options; the rest is the prompt |

ESC interrupts a turn and returns to the prompt; Up/Down walk earlier queries.
Each turn ends with a footer reporting tokens, cache hit rate, cost, context and
speed.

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
| `src/bash.c` | the tool: run it, log it, hand back head and tail |
| `src/ctx.c` | context eviction under a token budget |
| `src/ui.c`, `src/tty.c` | footer, prompt, history, line editor, styling |
| `src/panes.c` | the Herdr pane view |
| `tests/` | unit, asan and pty suites |
| `tools/brave` | small Brave Search client the tool can call |

## License

MIT. See [LICENSE](LICENSE).
