# Wide glyphs break the prompt's column math

Status: **fixed on `prompt-glyph-width`.** One iterator, `glyph_len()` in
`src/tty.c` (lead byte + continuations, width from `wcwidth` under UTF-8,
else 1), now drives `disp_cols`, `clip_line`, `cwd_str`'s head trim and
`prompt_layout`'s wrap. `take_cols` is gone: its one caller (`cwd_str`) needed
"at least k columns", not "at most", so a wide glyph on the cut left the path a
column too long. `prompt_redraw` also turns autowrap off while it paints
(as the footer already did), so if the terminal's Unicode table disagrees with
glibc's the row clips instead of scrolling the region.

## The problem

The editor lays the prompt over rows of `avail = width - 3` columns and leans
on one assumption, written in the code: *"a row is never exactly the width and
the terminal never auto-wraps."* It counts **one column per non-continuation
byte** — the rule in `disp_cols()`:

```c
/* Screen columns in s[0..n): every byte that is not a UTF-8 continuation. */
```

A CJK or emoji glyph is one codepoint, several bytes, but **two** display
columns. The layout therefore under-counts every wide glyph by one, packs more
of them onto a row than physically fit, and the row crosses the terminal width.
The terminal auto-wraps — which is exactly the failure the wrapping editor fixed
for ASCII: the pinned scroll region scrolls, `> ` smears over the transcript,
and the caret lands on the wrong row.

## Evidence (measured, not inferred)

`wcwidth`, under a UTF-8 locale (the case `main()` sets up with
`setlocale(LC_CTYPE, "")`):

```
wcwidth(U+4E2D '中') = 2   wcwidth(U+1F600) = 2   wcwidth('A') = 1
```

Typing 15 `中` (30 *visual* columns) on a 40-column pty, the editor draws all
15 on one row and parks the caret at column 17:

```
> 中中中中中中中中中中中中中中中<ESC[[21;17H>
```

Column 17 is the byte count (2 prefix + 15 glyphs); the true caret column is 32.
At 37 glyphs the row is 76 physical columns, so it wraps — the bug.

## Why it is wider than the editor

`disp_cols()`/`take_cols()` also clip footer line 1 (cwd + git state) and the
footer bar itself (`clip_line`). There autowrap is off (`rmam`), so a wide line
clips rather than wraps — but it clips at the wrong column, so a long CJK path
is cut early or runs to the edge. One wrong rule, three call sites.

## The fix, in shape

One UTF-8 codepoint iterator plus `wcwidth`, replacing the lead-byte rule inside
`disp_cols`/`take_cols` and in `prompt_layout`'s wrap loop — the same decoder
serving both files, not a second mechanism.

- **Locale gate.** `wcwidth` returns `-1` for non-ASCII when the locale is not
  UTF-8. `utf8_locale()` already exists; when it is false, keep today's
  byte-count rule, so a `C` locale behaves exactly as now.
- **Clamp the widths.** `0` (combining marks) costs no column; `-1`
  (unprintable/unknown) counts as `1` so a stray byte still advances the caret.

Net: roughly line-neutral — a small iterator against the byte loops it removes.

## Tests

- Unit: `disp_cols("中文") == 4`; `take_cols` never splits a codepoint at a
  column boundary; an emoji counts 2.
- pty: type enough `中` to exceed the width and assert (as the existing ASCII
  long-line test does) that every caret CUP stays within the width and the block
  spans more than one row. `tests/pty_history.c`.

## Decisions

- **Width source:** `wcwidth` behind the existing `utf8_locale()` gate; no
  range table.
- **Scope:** editor and footer both; they share the iterator.
- **Not fixed:** a literal tab in a pasted block still counts one column
  (`wcwidth('\t')` is -1) though the terminal moves to the next tab stop. With
  autowrap off it can misplace the caret but can no longer scroll the region.
