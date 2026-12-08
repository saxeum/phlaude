> **Status (done, differently).** Implemented as six modules plus `chat.c`:
> `src/{util,json,tty,ui,api,bash}`. Not the 24-file layout below — the
> per-module externs it proposes buy nothing at this size (LTO re-optimises
> everything at link, so a module edit saves ~0.2s, not a rebuild), and its
> test seams are met by `tests/test.c` (`make test`) instead. (An e2e harness
> lived here for a while; it was removed.) Kept for the dependency analysis,
> which is what made the split safe.

# Splitting `chat.c` into modules

`chat.c` is one 1901-line translation unit. It already has eleven banner
sections; they are a de-facto module map. The only thing missing is the
`static` boundary: everything is in one file, so nothing is linkable, nothing
is testable, and every edit recompiles the whole program.

The plan below keeps the same code, cut along the existing banners, with the
handful of shared types/globals moved into small headers. It adds one Makefile
change and one test seam. No logic changes are required to do the split; the
bugs in REVIEW.md are easier to fix *after* it, in isolation.

## Target layout

```
chat.c            (top-level aggregator: #include the modules, or see "single-file" below)
src/
  util.c  util.h      buf, xstrdup, now_s, die, put_utf8
  json.c  json.h      hexval, jdec, jspan, jkey, jfield, jdbl, jnum, json_escape
  config.h            MODEL_ID, MODEL_NAME, DEFAULT_BASE, KEY_NAME, limits
  ui.c    ui.h        g_tty, g_ui, C_* colours, ewf, term_width, utf8_locale,
                      disp_cols, take_cols
  term.c  term.h      g_cbreak, tty_cbreak/cooked/restore, key_poll,
                      on_sigint, g_cancel
  msg.h               Msg, ToolCall (types only)
  history.c history.h g_msg, g_nmsg/g_cap_msg, push_msg, trim_history, msg_free
  api.c   api.h       Stream + curl, think_*, handle_chunk, handle_line,
                      sse_write, stream_request, api_init
  bash.c  bash.h      BashArgs, parse_bash_args, log_dir, run_bash, cap_result,
                      log_summary, emit_range, head/tail_end_of, EchoFilter,
                      echo_filtered, drain_to, BgJob, remember_background,
                      reap_background, bash_tool_desc/params
  stats.h             g_foot, TurnStats (types + extern counters)
  agent.c agent.h     foot_add_usage, run_tool_turn, agent_turn
  footer.c footer.h   tok_str, cwd_str, eol, footer_text, footer_put, draw_prompt
  prompt.c prompt.h   g_hist, hist_push, drop_last_char, prompt_redraw,
                      prompt_done, sanitize_line, read_line_ui
  main.c              env_file_get, setup_curl glue, CLI, main loop
tests/
  ...
```

## Why these cuts (dependency edges I traced)

- **`util` / `json` are the bottom of the graph.** `jdec` calls `put_utf8`,
  `json_escape` uses `buf`, `buf_reserve` calls `die`. Nothing in `util` or
  `json` refers to a `Msg`, a `Stream`, a tty, or curl, so they move first and
  become pure, unit-testable leaves.
- **The terminal and the "session/stream" types are tangled together.** The
  banner at line 313 is labelled *terminal* but actually holds `ToolCall`,
  `Msg`, `g_msg`, `push_msg`, the `Stream` struct and `stream_free`. Regroup:
  world-facing tty code → `term.c`; the message types and history array →
  `msg.h` + `history.c`; the `Stream` struct → `api.h`.
- **`Stream` belongs to the SSE parser.** `agent_turn` only *reads* usage
  fields and moves the finished `content`/`tc` buffers out of it; the parser
  owns the filling. So `Stream` and `stream_request` live in `api.c`, exposed
  through `api.h`.
- **The bash tool schema is shared by the request builder and the arg
  parser.** `TOOL_DESC` (line 55) is embedded by `stream_request` (in the curl
  section) and matched by `parse_bash_args` (in the tool section). Rather than
  putting a bash string in the API module, `bash.h` exposes
  `bash_tool_desc()` and `bash_tool_params_json()`, and `api.c` composes the
  request from them. That keeps `api.c` provider-shaped, not tool-shaped.
- **`g_foot` is written by the loop and read by the footer.** It is the one
  genuinely shared mutable struct. Put the type and `extern` in `stats.h`,
  define it in `agent.c`, and let `footer.c` read it. One-way edge:
  `footer.c -> stats.h`.
- **`draw_prompt` belongs with the footer, not the prompt.** It writes the
  three-line footer *and* the prompt row; `prompt_redraw` (prompt editor) calls
  it. Keep it in `footer.c` so the edge is `prompt.c -> footer.c`, never the
  reverse.

### The three things that create cycles, and the fix

1. **Colours depend on `g_tty`, and `g_tty` is set in `main`.** Every module
   wants `C_ERR`/`C_DIM`/`ewf`. Fix: `ui.h` holds `extern int g_tty, g_ui;`
   and the `C_*` macros (macros expand at the use site, so they cost nothing
   and pull in no symbol). `ui.c` defines the two ints and `ewf`.
2. **`g_cancel` is written by the SIGINT handler and read by `api.c`,
   `bash.c`, `agent.c`.** Fix: `term.h` holds `extern volatile sig_atomic_t
   g_cancel;`, `term.c` defines it and installs the handler. `agent.c` and
   `main.c` reset it via the extern.
3. **`push_msg` reallocs `g_msg`, which several modules walk.** Fix:
   `history.h` owns the array; `push_msg` returns a `Msg*` that is immediately
   copied out (the code already does this dance in `run_tool_turn`). No module
   indexes `g_msg` directly except `history.c` and the request builder in
   `api.c`, which gets a read-only accessor `history_at(i)` / `history_len()`.

Resulting dependency layers (each only depends on the ones above it):

```
util, json, config
  ui, term
    history, stats
      bash, footer
        api            (uses bash tool schema, history, ui, term)
        agent          (uses api, bash, history, stats, ui, term)
        prompt         (uses ui, term, footer)
          main         (uses all)
```

No cycles.

## Per-file move list (current line ranges)

| new file | lines now | symbols |
|---|---|---|
| `config.h` | 42–52, 55–63 | `MODEL_*`, `DEFAULT_BASE`, `KEY_NAME`, `MAX_*`, `HEAD/TAIL_LINES`, `ASYNC_DEFAULT_MS`, `TOOL_DESC` (moves to `bash.c`) |
| `util.c` | 65–171 | `buf_*`, `xstrdup`, `now_s`, `put_utf8`, `die` |
| `json.c` | 172–289 | `hexval`, `jdec`, `jspan`, `jkey`, `jfield`, `jdbl`, `jnum`, `json_escape` |
| `ui.c` | 290–311, 368–375, 1320–1352 | `g_tty`, `g_ui`, `C_*`, `term_width`, `ewf`, `utf8_locale`, `disp_cols`, `take_cols` |
| `term.c` | 313–366 | `g_cbreak`, `g_tio`, `g_cancel`, `tty_*`, `on_sigint`, `key_poll` |
| `msg.h` | 377–391 | `ToolCall`, `Msg` |
| `history.c` | 392–405, 648–665 | `g_msg`, `push_msg`, `trim_history`, add `msg_free` |
| `api.c` | 407–647, 667–799, plus curl globals at 440–446 | `Stream`, `stream_free`, `think_*`, `handle_chunk`, `handle_line`, `sse_write`, `stream_request`, `api_init` |
| `bash.c` | 801–1140, `TOOL_DESC` | `BashArgs`, `parse_bash_args`, `log_dir`, `run_bash`, `cap_result`, `log_summary` family, `EchoFilter`, `echo_filtered`, `drain_to`, `BgJob`/reap |
| `stats.h` | 1141–1155 | `TurnStats`, `g_foot` (struct + extern) |
| `agent.c` | 1148–1155, 1156–1164, 1167–1319 | `g_foot` definition, `foot_add_usage`, `run_tool_turn`, `agent_turn` |
| `footer.c` | 1353–1526 | `tok_str`, `cwd_str`, `eol`, `footer_text`, `footer_put`, `draw_prompt` |
| `prompt.c` | 1475–1504, 1527–1669 | `sanitize_line`, `g_hist`, `hist_push`, `drop_last_char`, `prompt_redraw`, `prompt_done`, `read_line_ui` |
| `main.c` | 1670–1901 | `env_file_get`, `setup_curl`, `main` |

Sizes are balanced: nothing over ~350 lines, `util`/`json`/`term`/`ui` each
under 150.

## What each header exposes

Exactly the symbols the next layer needs, nothing else. Sketch:

```c
/* util.h */
typedef struct { char *p; size_t n, cap; } buf;
void buf_add(buf*, const char*, size_t);
void buf_adds(buf*, const char*);
void buf_addc(buf*, char);
void buf_addf(buf*, const char*, ...);
void buf_copy(buf*, const buf*);
void buf_free(buf*);
char *xstrdup(const char*);
void  die(const char*, ...);
double now_s(void);
void put_utf8(buf*, unsigned);

/* json.h */
void jdec(buf*, const char*, size_t);
const char *jspan(const char*, size_t*);
const char *jkey(const char*, const char*);
const char *jfield(const char*, const char*, const char**, size_t*);
double jdbl(const char*, const char*, double);
long   jnum(const char*, const char*, long);
void   json_escape(buf*, const char*, size_t);

/* ui.h */
extern int g_tty, g_ui;
#define C_DIM  (g_tty ? "\033[2m" : "")
... /* the rest of the colours */
void ewf(const char*, const char*, ...);
int  term_width(void);
int  utf8_locale(void);
size_t disp_cols(const char*, size_t);
size_t take_cols(const char*, size_t, size_t);

/* term.h */
extern volatile sig_atomic_t g_cancel;
void tty_cbreak(void);
void tty_cooked(void);
void tty_restore(void);
int  key_poll(int, int*);

/* history.h */
#include "msg.h"
Msg *push_msg(const char*);
void trim_history(void);
void msg_free(Msg*);
int  history_len(void);
Msg *history_at(int);

/* api.h */
typedef struct { ... } Stream;     /* the current struct, unchanged */
int  api_init(const char *base, const char *key, int quiet_reasoning);
int  stream_request(Stream*);
void stream_free(Stream*);
void foot_add_usage(Stream*);

/* bash.h */
typedef struct { char *command, *description; long async_ms; } BashArgs;
int  parse_bash_args(const char*, BashArgs*);
const char *log_dir(void);
int  run_bash(const char *cmd, long async_ms, const char *logpath, buf *out);
void cap_result(buf*);
long log_summary(int fd, const char *path, buf *out, long nl);
void reap_background(void);
const char *bash_tool_desc(void);
void bash_tool_params_json(buf*);

/* agent.h */
typedef struct { ... } TurnStats;
int agent_turn(TurnStats*);
```

`main.c` becomes: parse argv, load key, `api_init`, push the system prompt,
then either `agent_turn` once or the read loop. Roughly the same, minus the
`env_file_get`/`setup_curl` bodies if those move to a small `config.c`.

## Two intentional consolidations

- **`env_file_get`** has nothing bootstrap-specific going on; it reads
  `~/.env`. It is a leaf that only needs `xstrdup`. Move it to `util.c` (or a
  `dotenv.c`) so it can be tested without a key, a tty, or curl.
- **`setup_curl`** currently pokes `g_curl`/`g_multi`/`g_body` globals defined
  in the curl section. Fold it into `api.c` as `api_init(base, key, quiet)`;
  keep those globals `static` inside `api.c`. Then `main` never touches a
  `CURL*`.

## Build change

One rule per object, with the existing `-MMD -MP` deps already in place:

```make
SRC := $(wildcard src/*.c)
OBJ := $(SRC:.c=.o)

chat: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

-include $(OBJ:.o=.d)
```

Keep `debug:` pointing at the same `$(OBJ)` so ASan covers every module.

## Testing

The split only pays off if the leaves become linkable. Concrete seams, in
increasing cost:

1. **No fork, no tty — straight unit tests.** `json`/`util`: feed a string,
   check `jfield`/`jdec`/`json_escape` round-trips, including the surrogate
   pair and the `\uXXXX` path. `disp_cols`/`take_cols` against UTF-8 samples.
   `parse_bash_args` against good/bad/partial tool-call JSON.
2. **fd-in / buf-out — no process needed.** `emit_range`, `head_end_of`,
   `tail_start_of`, `log_summary`, `cap_result`: write a fixture file (or a
   pipe), pass its fd, assert the head/tail/omission markers. These are pure
   today except for being `static`; just un-static them and declare in
   `bash.h`. This is where REVIEW.md items like the `MAX_PART` truncation and
   the O(filesize) line count can be pinned by a test. (Several of these now
   are: `tests/test.c` covers `log_summary` and `cap_result`.)
3. **SSE parser without a socket.** Split `handle_line` into a pure
   `sse_feed(Stream*, const char*, size_t)`; `sse_write` (the curl callback)
   becomes a one-line adapter. Then a `tests/` mock server (see REVIEW.md), or
   cheaper, replaying captured SSE bytes through `sse_feed`, can assert the
   "two tool calls in one delta" bug (#1) and the empty-response bug (#2)
   directly, with no network.
4. **Loop with a fake stream.** `agent_turn` only calls `stream_request`,
   `run_tool_turn` (→ `run_bash`), `history`, `stats`, `ui`. Give `api.h` a
   function-pointer hook (`static int (*stream_fn)(Stream*) = stream_request;`)
   and `bash.h` a `run_bash` hook; a test can drive multi-iteration tool loops
   and ESC-cancel paths deterministically.
5. **The one thing still hard to test** is the tty/footer geometry
   (`draw_prompt`, `prompt_redraw`, the `\033[1A` assumptions REVIEW.md flags
   for CJK). Those want a pty harness (forkpty), which is a separate, later
   project — but confining them to `footer.c` + `prompt.c` means the rest of
   the suite never needs a terminal.

## Keeping the single-file ethos (optional)

The project's selling point is a small, single-binary agent. If you want to
keep `chat.c` as a distributable, add an `amalgamate` target that concatenates
`src/*.c` (headers inlined, `static` re-applied) into the existing `chat.c`:

```make
amalgamate: $(SRC)
	cat src/config.h src/util.c src/json.c ... > chat.c
```

Develop against `src/`, ship the concatenation. The build stays one file for
users; the code stays modular for you.
