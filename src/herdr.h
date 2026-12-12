/* herdr.h -- the second tool: drive the Herdr terminal workspace manager.
   A thin execvp("herdr", ...) wrapper that passes the model's arguments as
   argv, so pane text and agent prompts never touch a shell and never need
   quoting. */
#ifndef CHAT_HERDR_H
#define CHAT_HERDR_H

#include "util.h"
#include "backend.h"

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
int run_herdr(Backend b, char *const argv[], long async_ms, const char *logpath,
              buf *out);

/* Split one command line into argv tokens. Caller frees with argv_free.
   Returns the token count (0 when empty). Exposed for tests. */
int split_argv(const char *line, char ***out);

/* Free a token vector from split_argv. */
void argv_free(char **argv);

/* The tool schema the request advertises, and the same description as text,
   for the given backend (CLI vs native desktop app). Right-click tool routing
   for a native call is decided by herdr_program_argv. */
const char *herdr_tool_desc_b(Backend b);
void herdr_tool_params_b(buf *out, Backend b);

/* Rewrite argv (["herdr", token, ...]) into the vector to exec for a native
   call: herdr-app app commands get "do" after the program name, plain
   hc/hc-template commands stay hc. Allocates a fresh argv; 0 frees the input
   on success. Returns the new argv. */
char **herdr_program_argv(Backend b, char **argv);

#endif
