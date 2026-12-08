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
- Each reader is `/bin/cat` run past the pane shell (`run_cat`), so the pane
  shows a `$ /bin/cat ...` line and shuts down on EOF; the absolute path also
  dodges a shadowing `cat` alias/function in the user's rc.

The split is made from the *original* pane id (`herdr pane split --pane <id>`,
which leaves focus in the conversation pane). The conversation pane keeps its
own layout: the pinned bottom-bar footer and its prompt are drawn there as
usual (`status_init`/`draw_prompt`), and the transcript stays the terminal's
normal scrollback. Reasoning and tool output are the only things routed to the
side panes, so native search, copy, `script` and piping all keep working.

## Interaction model

The side panes carry reasoning and tool output only; they do not own the
conversation pane's layout, so the footer stays pinned there.

The keyboard is handed back and forth by phase. **At the prompt** the terminal
keeps it: the editor loop reads **whole cooked lines** (`panes_prompt()` is
true, `tty_cbreak` yields), so the terminal's own line editing — and therefore
Up/Down history — is what you get. That is the one thing the pane view gives
up. **During a turn** chat takes the keyboard back (`panes_prompt()` is false,
`tty_cbreak` and `key_poll` go live), so ESC still interrupts a running command
and `^C` still cancels: a wedged tool is cancellable even in the pane view.

A command that reads the terminal it inherited is `SIGTTIN`-stopped by the
kernel (`state T`). `run_bash` polls with `WUNTRACED`, sees the stop, kills the
group and reports it — instead of spinning on an unchanged child while a
swallowed ESC could never end it.

## Lifetime

- Panes are split when the session starts and closed by an `atexit` handler
  (`panes_close`), which also unlinks both FIFOs. The `cat`s see EOF and exit.
- A hard kill (`kill -9`) skips `atexit`. The panes are labelled
  `chat: reasoning` and `chat: tool` so they are identifiable; close them with
  `herdr pane close <id>`. Stale FIFOs are in `/tmp/chat-panes-<pid>.<think|tool>`.
- Teardown closes both FIFO write ends **before** it closes the panes: a pane
  whose reader is mid-`close` then cannot leak past its window. The `cat`s
  still running from a hard-killed session are the `/bin/cat` processes in the
  labeled panes.

## Testing

`make test` covers `herdr_parse_pane_id`. The rest needs a live Herdr session
to drive `panes_split`/`pane run` and read the panes back; there is no offline
harness for it.
