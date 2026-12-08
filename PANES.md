# `--panes`: the experimental Herdr pane view

A long `find /` or a slow build scrolls the conversation away, and a reasoning
stream makes it worse. `--panes` moves both out of the transcript and into two
extra panes beside it:

```
+---------------------+----------------+
|                     |  reasoning     |   src/panes.c
|   conversation      |  (grey italic) |
|   prompt + footer   +----------------+
|   + answer          |  tool output   |
|                     |  (live)        |
+---------------------+----------------+
```

Off unless asked for. `chat --panes` does nothing special outside Herdr.

## How it works

Each pane runs a shell `cat` reading a FIFO; chat holds the write end.

- Reasoning is decoded in `api.c` (`show_reasoning`) and written to the top
  pane instead of being drawn inline.
- Live command output is written to the bottom pane by the echo filter in
  `bash.c` (`echo_filtered`), replacing the terminal echo.

The split is made from the *original* pane id (`herdr pane split --pane <id>`,
which leaves focus in the conversation pane). The conversation pane keeps its
own layout: the pinned bottom-bar footer and its prompt are drawn there as
usual (`status_init`/`draw_prompt`), and the transcript stays the terminal's
normal scrollback. Reasoning and tool output are the only things routed to the
side panes, so native search, copy, `script` and piping all keep working.

## Interaction model

The side panes carry reasoning and tool output only; they do not own the
conversation pane's layout, so the footer stays pinned there. What chat gives
up is the raw-mode keyboard: `tty.c` guards `tty_cbreak` and `key_poll` on
`panes_active()`, and the editor loop reads **whole cooked lines** instead. The
cost is the in-chat line editor: Up/Down history and ESC-to-interrupt are
unavailable in this mode. `^C` still cancels a running command, because the
SIGINT handler is installed regardless of raw mode.

## Lifetime

- Panes are split when the session starts and closed by an `atexit` handler
  (`panes_close`), which also unlinks both FIFOs. The `cat`s see EOF and exit.
- A hard kill (`kill -9`) skips `atexit`. The panes are labelled
  `chat: reasoning` and `chat: tool` so they are identifiable; close them with
  `herdr pane close <id>`. Stale FIFOs are in `/tmp/chat-panes-<pid>.<think|tool>`.

## Testing

`make test` covers `herdr_parse_pane_id`. The rest needs a live Herdr session
to drive `panes_split`/`pane run` and read the panes back; there is no offline
harness for it.
