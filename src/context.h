/* context.h -- project instruction files folded into the system prompt.

   At startup the agent looks for AGENTS.md next to the code it is pointed at,
   the way other coding agents do, so repo conventions do not have to be
   re-stated in every prompt. The files are read once and appended to the
   pinned system message: fixed for the session, so the prompt cache still
   holds. */
#ifndef CHAT_CONTEXT_H
#define CHAT_CONTEXT_H

#include <stddef.h>

#include "util.h"

/* Append the instruction files that apply to `cwd` to the system prompt buffer
   `dst`. Order is global first, then the repository root down to `cwd`, so the
   most specific rules come last. `home` holds the global file at
   <home>/.config/phlaude/AGENTS.md; pass NULL to skip it. In each directory
   AGENTS.override.md wins over AGENTS.md. Returns the number of files
   appended; 0 when $CHAT_NO_AGENTS is set, when nothing is found, or when the
   combined size would exceed the budget. */
int context_append(buf *dst, const char *cwd, const char *home);

/* The instruction file for one directory (override first), or NULL. Caller
   frees. Split out so it is unit-testable without a session. */
char *context_find_file(const char *dir);

/* Total byte budget for the concatenated files: $CHAT_AGENTS_MAX when it is a
   positive integer, else the default (32 KB). */
size_t context_budget(void);

#endif
