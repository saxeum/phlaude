/* bash.h -- the one tool. Runs a command in a subshell, keeps its output in a
   log file, hands back the head and tail of that log, and leaves a command
   that outlives its deadline running in its own process group. */
#ifndef CHAT_BASH_H
#define CHAT_BASH_H

#include "util.h"

typedef struct {
  char *command;
  char *description;
  long async_ms;
} BashArgs;

/* Parse the tool-call arguments. Returns 0 (and frees nothing) if there is no
   "command" in them. */
int parse_bash_args(const char *json, BashArgs *a);
void bash_args_free(BashArgs *a);

/* Where command logs go ($TMPDIR/chat-bash). Kept for the session. */
const char *log_dir(void);

/* Run cmd, echoing output live; the result (head/tail plus exit status) lands
   in out. Returns 1 if the user interrupted it with ESC. */
int run_bash(const char *cmd, long async_ms, const char *logpath, buf *out);

/* The shared runner beneath run_bash and run_herdr: spawn argv, poll the log,
   honour ESC and the async deadline, leave an overrun in its own process
   group. argv_is_bash runs argv[0] through `/bin/bash -c`; otherwise argv is
   exec'd directly. Returns 1 if the user interrupted it with ESC. */
int run_program(char *const argv[], int argv_is_bash, long async_ms,
                const char *logpath, buf *out);

/* Head/tail summary of a finished log into out; nl is its line count as
   counted while draining. Returns the line count. Exposed for tests. */
long log_summary(int fd, const char *path, buf *out, long nl);

/* Keep one tool result within a sane size before it enters the conversation. */
void cap_result(buf *out);

/* Report background jobs that have since finished. */
void reap_background(void);

/* The tool schema the request advertises, and the same description as text. */
const char *bash_tool_desc(void);
void bash_tool_params(buf *out);

#endif
