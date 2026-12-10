# phlaude

A CLI chat agent in C. One model (DeepSeek via OpenRouter), one tool (bash),
streaming SSE, an evicting context window, and an experimental pane view.

**Live example — the coding agent that built this repo runs the same binary.**
`chat` is small on purpose: one transcript, one tool, no permission checks.
Commands the model sends run immediately as you, so treat it as a sharp knife.

## Bootstrap

Two files, or two env vars. The program reads the key from the environment
first, then falls back to `~/.env`:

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
| `--panes` | experimental: reasoning and tool output in Herdr panes |
| `--` | end of options; the rest is the prompt |

ESC interrupts a turn and returns to the prompt; Up/Down walk earlier queries.
Each turn ends with a footer reporting tokens, cache hit rate, cost, context and
speed.

## Tests

```bash
make test       # unit suite (tests/test.c)
make test-asan  # the same suite under ASAN/UBSAN
make test-pty   # drive the real binary on a pty (Up/Down history)
```

## Layout

| Path | Job |
| ---- | --- |
| `chat.c` | the program: CLI, conversation, turn loop, session |
| `src/api.c` | wire types, request building, SSE parsing, usage and cost |
| `src/bash.c` | the tool: run it, log it, hand back head and tail |
| `src/ctx.c` | context eviction under a token budget |
| `src/ui.c`, `src/tty.c` | footer, prompt, history, line editor, styling |
| `src/panes.c` | experimental Herdr pane view |
| `tests/` | unit, asan and pty suites |
| `tools/brave` | small Brave Search client the tool can call |

## License

MIT. See [LICENSE](LICENSE).
