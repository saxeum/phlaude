/* api.h -- the conversation's wire types and the OpenRouter chat stream:
   request building, SSE parsing, reasoning display, usage and cost. */
#ifndef CHAT_API_H
#define CHAT_API_H

#include <stdio.h>

#include "util.h"

#define MAX_TOOL_CALLS 16

/* What the client talks to. MODEL_ID is the default OpenRouter model id;
   override it per-run with $CHAT_MODEL. MODEL_NAME is the default short label
   the footer and --help show; $CHAT_MODEL_NAME overrides that. MODEL_ID and
   MODEL_NAME are only the defaults -- always read the resolved values through
   model_id()/model_name() so an override takes effect. */
#define MODEL_ID "deepseek/deepseek-v4.1-flash"
#define MODEL_NAME "deepseek-v4.1-flash"
#define DEFAULT_BASE "https://openrouter.ai/api/v1"
#define KEY_NAME "OPENROUTER_API_KEY"

/* OpenRouter serves this model from 30+ upstreams. With the default
   auto-routing a request can land on a different backend each time, and
   prompt caching is per-backend: the cache only hits if the *same* provider
   handles consecutive requests. Pin a priority order so the prefix cache is
   reused. allow_fallbacks stays true, so a provider that is down or over
   capacity still fails over rather than erroring; a fallback is rare enough
   that the occasional cold cache is worth the resilience.

   Override with $CHAT_PROVIDERS (comma-separated) to pick providers closer
   to you or cheaper ones; empty means OpenRouter's default auto-routing. */
#define DEFAULT_PROVIDERS "Together,BaseTen,CoreWeave,DeepInfra"

typedef struct {
  char *id;
  char *name;
  buf args; /* raw, still JSON-escaped: re-emitted verbatim */
} ToolCall;

typedef struct {
  char *role;
  char *content;      /* NULL allowed for assistant-with-tool-calls */
  ToolCall *tcs;      /* assistant only */
  int ntc;
  char *tool_call_id; /* tool only */
} Msg;

void msg_free(Msg *m);

/* One request's worth of streamed response. Zero it before use. */
typedef struct {
  buf content;
  buf reasoning;
  ToolCall tc[MAX_TOOL_CALLS];
  int ntc;
  char finish_reason[32];
  buf line; /* partial SSE line */
  buf raw;  /* non-SSE response body */
  long ptok, ctok, rtok, cached;
  double cost;
  int have_usage;
  int have_content, have_reasoning, need_nl, overflow, thinking_open;
  int tcol, tindent; /* thinking: current column, "indent not yet written" */
  buf tword;         /* thinking: word being collected for wrapping */
  double t0, t_first, t_last;
  int done;
} Stream;

void stream_free(Stream *st);

/* Serialize the tool catalog (the request body's "tools" array). Exposed so
   the tests can brace-check it and confirm both tools are present. */
void tools_json(buf *o);

/* Close an open reasoning block: finish the line, restore the terminal's
   colour. Safe to call when no block is open. */
void thinking_close(Stream *st);

/* Is the terminal in raw mode? The stream waits on stdin only then. */
int tty_raw(void);

/* Feed raw SSE bytes into st, splitting on newlines and parsing each data:
   line. The curl write callback wraps this; the unit tests call it directly
   to exercise the SSE parser with no socket. */
void sse_feed(Stream *st, const char *ptr, size_t n);

/* Point the client at base with key; quiet hides the reasoning stream. */
int api_init(const char *base, const char *key, int quiet);

/* The model to talk to: $CHAT_MODEL if set and non-empty, else MODEL_ID.
   Resolved once from the environment. */
const char *model_id(void);

/* The short label the footer shows: $CHAT_MODEL_NAME if set and non-empty;
   else the $CHAT_MODEL id if that was overridden, so the label is never stale;
   else MODEL_NAME. Resolved once from the environment. */
const char *model_name(void);

/* Pick a model string: envval if non-empty, else def. Pure, so the override
   rule is unit-tested without touching the environment. */
const char *model_pick(const char *envval, const char *def);

/* Append an OpenRouter "provider" object pinning the upstream list (csv),
   or nothing when csv is empty. Testable without a socket. */
void providers_json(buf *o, const char *csv);

/* One request for the whole conversation. 0 ok, -1 error, -2 interrupted. */
int stream_request(Stream *st, const Msg *msgs, int nmsgs);

/* The request that would be sent, printed as pretty JSON: the model, provider
   pin and the first max_msgs messages (the system prompt and the opening
   exchange), then the tool schema. Nothing is sent. max_msgs <= 0 means all.
   Backs `chat -v` and the `/head` command. */
void request_dump(const Msg *msgs, int nmsgs, int max_msgs, FILE *out);

#endif
