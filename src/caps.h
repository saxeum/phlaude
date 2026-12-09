/* caps.h -- terminal capabilities, looked up in terminfo the way ncurses
   does, instead of hardcoding ANSI.

   The pinned status bar has to set a scroll region, address rows, save and
   restore the cursor, clear lines and toggle autowrap. ncurses never writes
   those bytes itself: it asks the terminfo database (`csr`, `cup`, `cuu`,
   `el`, `ed`, `sc`, `rc`, `smam`, `rmam`) and, crucially, if a capability is
   *absent* it does not use it. Skipping is the whole point -- a hardcoded
   `\033[1;%dr` is simply wrong on a terminal without a scroll region.

   So this module copies ncurses: it reads the same database (via ncurses's
   own libtinfo) and emits every string through tputs(), which processes the
   terminfo padding (`$<5>`) that a raw write would leak to the screen.

   Policy:
     * `csr` has no fallback: caps_has_csr() is false when it is absent, and
       the caller then keeps the plain inline layout rather than pinning.
     * the other sequences fall back to the VT100 escapes, matching what chat
       emitted before, so a sparse terminfo (e.g. TERM=dumb) does not regress.

   Coordinates are 0-based; terminfo's %i adds the one. */
#ifndef CHAT_CAPS_H
#define CHAT_CAPS_H

#include "util.h"

/* Open terminfo once. Safe to call repeatedly; a failure (unknown TERM)
   leaves caps_has_csr() false. */
void caps_init(void);

int caps_has_csr(void);  /* the terminal can set a scroll region */

void cap_csr(buf *b, int top, int bot); /* change_scroll_region, 0-based */
void cap_cup(buf *b, int row, int col); /* cursor_address, 0-based */
void cap_cuu(buf *b, int n);            /* cursor_up n rows */
void cap_cub(buf *b, int n);            /* cursor_left n cols */
void cap_cuf(buf *b, int n);            /* cursor_right n cols */
void cap_el(buf *b);                    /* clr_eol */
void cap_ed(buf *b);                    /* clr_eos */
void cap_sc(buf *b);                    /* save_cursor */
void cap_rc(buf *b);                    /* restore_cursor */
void cap_smam(buf *b);                  /* autowrap on */
void cap_rmam(buf *b);                  /* autowrap off */
void cap_be(buf *b);                    /* begin bracketed paste */
void cap_bd(buf *b);                    /* end bracketed paste */

#endif
