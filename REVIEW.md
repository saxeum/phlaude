# Review of chat.c (2026-12-08)

Scope: all 1317 lines of `chat.c`, plus `Makefile`. Built with
`-Wall -Wextra -Wpedantic -Wshadow -Wconversion` (clean) and exercised against a
mock SSE server. Nothing was changed in the working tree; patches below were
tested on a copy under `/tmp/mocktest`.

> **Status (2026-12-08).** Every verified bug and most of the polish items are
> fixed in the module tree (`chat.c` + `src/*.c`). The mock SSE server the review
> asked for was implemented as a Python harness (`tests/mock.py` + `tests/e2e.py`,
> `make e2e`); it has since been deleted. Offline coverage is the C unit suite in
> `tests/test.c` (`make test`).
>
> **#1 now has a regression test.** The SSE line-splitter was exposed as
> `sse_feed()` (`src/api.[ch]`), so `tests/test_sse_tool_calls()` drives the real
> `handle_line`/`handle_chunk` path with no socket: it feeds a one-delta/two-call
> stream (the review's exact reproduction), arguments split across deltas, and a
> delta split mid-read. Verified to fail against the pre-fix parser (`st.ntc ==
> 1`, the second call dropped) and pass after. The multi-call fix was also
> re-checked end-to-end against a throwaway SSE mock: both `echo ONE`/`echo TWO`
> ran and the follow-up request carried both `a1`/`b2` tool results.
>
> The empty-response path (#2) still has no regression test; `tests/test.c`
> covers the parser but not the retry/history logic in `chat.c`. A C or shell
> stand-in for the mock server would close that remaining gap.

## Verified bugs

### 1. Multiple tool calls in one SSE delta are silently dropped (serious)

`handle_chunk` takes only the *first* `"index":` in a chunk and runs
`jfield(tc,...)` once. A delta carrying two calls produced:

```
[bash] first / $ echo ONE          # "echo TWO" never ran
req2 assistant tool_calls: [('a1', ...ONE...)]   # b2 gone
```

The model thinks it issued two commands; one vanished. Fix by walking each
index and slicing the delta per call (tested, works):

```c
  const char *tc = strstr(j, "\"tool_calls\":");
  if (tc) {
    const char *endall = j + strlen(j), *p = tc;
    for (;;) {
      const char *ip = strstr(p, "\"index\":");
      if (!ip) break;
      int idx = (int)strtol(ip + 8, NULL, 10);
      if (idx < 0) idx = 0;
      if (idx >= MAX_TOOL_CALLS) break;        /* or surface an error */
      const char *next = strstr(ip + 8, "\"index\":");
      buf seg = {0};
      buf_add(&seg, ip, (size_t)((next ? next : endall) - ip));
      while (st->ntc <= idx) memset(&st->tc[st->ntc++], 0, sizeof(ToolCall));
      ToolCall *t = &st->tc[idx];
      ... /* jfield(seg.p, ...) as today */
      buf_free(&seg);
      if (!next) break;
      p = next;
    }
  }
```

Caveats: this assumes `index` precedes `id`/`arguments` (true for
OpenAI/DeepSeek streaming) and that every delta carries `index`. The robust fix
is to replace the `strstr` parser with jsmn (~200 lines, single header); that
also removes the remaining fragility and the `MAX_TOOL_CALLS` clamp that
silently merges calls.

### 2. Empty response poisons the history

`push_msg("assistant")` happens *before* the `!m->content` check, so the next
request carries `{"role":"assistant","content":null}` (reproduced). Some
providers 400 on that. Move the check before `push_msg`, or pop the message on
error. Also print `st->raw` there -- it is freed two lines earlier, so a
200-with-JSON-error is reduced to `[empty response]`.

### 3. Arrow keys inject junk into the prompt

The ESC-strip loop removes only the `0x1b` byte, leaving the rest of the
sequence. Typing `ab<Up>c` produced the user message `'ab[Ac'` (reproduced in a
pty). Strip whole CSI sequences (`\033[` ... final byte `@`-`~`), or better:
don't filter at all -- drain ESC bytes with `key_poll(0,...)` right before
`getline` instead of rewriting the line.

### 4. `reasoning_content` is sent back in history

`stream_request` re-emits `m->reasoning` for every past assistant message.
DeepSeek documents that including `reasoning_content` in input returns 400 (and
where tolerated it doubles input tokens). Keep it for display only; drop it
from the request body. Worth checking against current API docs for the exact
model.

## Bugs by inspection

- **`setpgid` race** (`run_bash`): only the child calls `setpgid(0,0)`. If ESC
  arrives before the child gets there, `kill(-pid, SIGTERM)` hits a nonexistent
  group (ESRCH) and the command is orphaned while the agent reports it killed.
  Call `setpgid(pid, pid)` in the parent too, and fall back to `kill(pid, ...)`
  if the group kill fails.
- **`buf_addf` silently truncates at 512 bytes** and can cut mid-UTF-8.
  `[exit %d in %ldms, %ld lines, log %s]` embeds a path; with a long `TMPDIR`
  that is truncated. Use the two-pass `vsnprintf` idiom.
- **`key_poll` eats every keystroke**, not just ESC -- during streaming and
  during long commands any typeahead is swallowed and unechoed. Either only
  consume `0x1b`, or explicitly discard with a comment.
- **Cancel/SIGINT semantics**: exit status on ESC is `1`, same as an error --
  use `130`. And `tty_cbreak()` installs the SIGINT handler only when stdin is
  a tty, so `chat < file` or `echo ... | chat` dies on ^C via the default
  handler, leaving the tool's process group running. Install the handler
  unconditionally and let it set `g_cancel`.
- **Unbounded context**: `g_msg` is never trimmed; each tool result can be
  400 KB (`HEAD_LINES`+`TAIL_LINES` x `MAX_PART`). A few `find /` runs will
  blow the context window. Suggest capping per-result bytes and eliding old
  tool output (replace with `[earlier output elided]`) or a `/compact` command.
- **`log_summary` re-reads the whole log** on every call to count lines --
  O(filesize) per tool call, twice for the emit. For a 1 GB log that is
  noticeable. Cheaper: count newlines while streaming (already drained), or
  walk backwards from EOF for the tail and read only the head.
- **`open(logpath, ...)` lacks `O_LARGEFILE`**; `log_summary`'s `off_t` logic
  breaks on 32-bit for >2 GB logs.
- **`drain_to` ignores partial `write()`**; loop until all bytes are written.
- **ANSI passthrough**: command output is echoed raw, so a hostile file can
  emit terminal control sequences (title, clipboard (OSC 52), cursor games).
  Not a sandbox escape, but consider stripping ESC outside of `\n`/`\t` in the
  live echo.
- **Bar/prompt layout**: `disp_cols` counts every non-continuation byte as one
  column, so CJK/emoji (2 columns) overflow `ws_col` and wrap, which breaks the
  `\033[1A` assumption in `draw_prompt` and leaves the bar stranded. Either use
  `wcwidth`, or draw the bar *above* the prompt (simpler and robust).
  **Fixed (long input and pasted blocks).** The editor is now a wrapping
  multi-line block. `prompt_layout()` in `src/ui.c` lays the text over rows of
  `width-3` columns (a two-column prefix plus a one-column margin, so a row is
  never exactly the width and the terminal never auto-wraps), breaking at the
  width and at each `\n`; the pinned layout draws the block on the last rows of
  the scroll region and windows it when it outgrows the region. This is what
  makes a pasted block possible: with bracketed paste on (`cap_be`/`cap_bd`,
  terminfo `BE`/`BD`) `read_line_ui()` keeps the newlines literally and only
  Enter submits, so a multi-line paste arrives as one message instead of
  stopping at the first line. `prompt_done()` reprints the whole text on commit
  and the region scrolls it in. `tests/pty_history.c` drives a 100-char line
  and a three-line paste on a 40-column pty and fails if the block does not
  wrap, if any caret CUP leaves the width, or if the paste submits early; both
  fail on the pre-fix binary. The CJK `wcwidth` gap remains.
- `while (waitpid(-1, NULL, WNOHANG) > 0)` before each fork reaps finished
  async jobs and discards their status, so a background command that died is
  never reported anywhere.

## Polish

- CLI: add `-h/--help`, `--`, and reject unknown `-x` instead of treating it as
  prompt text.
- `bar_text` emits raw UTF-8 (`·`, `─`) regardless of locale; guard
  with `utf8_locale()` like `bar_render` does.
- curl: free the `curl_slist`, add `CURLOPT_LOW_SPEED_LIMIT/TIME` so a stalled
  stream cannot hang until ESC is pressed, and retry once on 429/5xx with
  `Retry-After`.
- `snprintf` of the `Authorization` header into `static char auth[512]`
  truncates absurdly long keys; harmless but easy to make dynamic.
- Makefile: keep warnings out of `CFLAGS ?=` (`CFLAGS ?= -O2` then
  `CFLAGS += -Wall ...`), add `-MMD -MP` deps,
  `$(shell pkg-config --cflags libcurl)`, and a `debug:` target with
  `-g -fsanitize=address,undefined`. Note `-march=native` makes the binary
  non-portable despite `-flto`; consider `-march=native` only in a `native`
  target.
- Log files in `$TMPDIR/chat-bash` are never cleaned up; either prune at
  startup or document it.

## Suggestion

Add the mock SSE server as `tests/` -- it caught #1 and #2 in minutes. The
Python version that once lived here was removed; a C or shell stand-in would keep
the SSE-parser and empty-response fixes covered without dragging in a Python
dependency.
