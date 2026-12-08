/* api.h -- the conversation's wire types and the OpenRouter chat stream:
   request building, SSE parsing, reasoning display, usage and cost. */
#ifndef CHAT_API_H
#define CHAT_API_H

#include "util.h"

#define MAX_TOOL_CALLS 16

/* What the client talks to. MODEL_ID is the OpenRouter model id. */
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
#define DEFAULT_PROVIDERS "DeepInfra,Fireworks,Together,DeepSeek"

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

/* Append an OpenRouter "provider" object pinning the upstream list (csv),
   or nothing when csv is empty. Testable without a socket. */
void providers_json(buf *o, const char *csv);

/* One request for the whole conversation. 0 ok, -1 error, -2 interrupted. */
int stream_request(Stream *st, const Msg *msgs, int nmsgs);

#endif
