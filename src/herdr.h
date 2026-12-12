/* herdr.h -- the second tool: drive the Herdr terminal workspace manager.
   A thin execvp("herdr", ...) wrapper that passes the model's arguments as
   argv, so pane text and agent prompts never touch a shell and never need
   quoting. */
#ifndef CHAT_HERDR_H
#define CHAT_HERDR_H

#include "util.h"

typedef struct {
  char **argv;   /* NULL-terminated: ["herdr", token, token, ...] */
  int argc;      /* count of tokens after "herdr" (for logging)
                    includes a synthetic "run" inserted for pane/agent */
  char *desc;    /* short summary, for the conversation header */
  long async_ms; /* still-running deadline; default like bash */
} HerdrArgs;

/* Split json's "command" into argv (shell-like, respecting quotes), then
   apply the safety rule: a bare "pane"/"agent" token is completed with "run".
   ans is required. Returns 1 when a non-empty command was parsed. */
int parse_herdr_args(const char *json, HerdrArgs *a);
void herdr_args_free(HerdrArgs *a);

/* Run argv as `herdr ...`, echo output live, head/tail into out. Same
   contract as run_bash. Returns 1 if the user interrupted with ESC. */
int run_herdr(char *const argv[], long async_ms, const char *logpath, buf *out);

/* Split one command line into argv tokens. Caller frees with argv_free.
   Returns the token count (0 when empty). Exposed for tests. */
int split_argv(const char *line, char ***out);

/* Free a token vector from split_argv. */
void argv_free(char **argv);

/* The tool schema the request advertises, and the same description as text. */
const char *herdr_tool_desc(void);
void herdr_tool_params(buf *out);

#endif
