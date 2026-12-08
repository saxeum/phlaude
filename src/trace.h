/* trace.h -- the session trace: one JSONL record per request, an offline
   account of what each request cost and how the cache behaved.

   You cannot study a compaction policy without recorded traces to replay
   offline, so this is the foundational enabler for every context decision.
   Records are append-only lines in $CHAT_TRACE_DIR (or
   $HOME/.chat/sessions), named "<pid>-<unix time>.jsonl". An empty
   $CHAT_TRACE_DIR disables tracing. */
#ifndef CHAT_TRACE_H
#define CHAT_TRACE_H

#include <stdio.h>

#include "util.h"

/* The directory traces go to, or NULL to disable. $CHAT_TRACE_DIR wins
   (empty = off); otherwise $HOME/.chat/sessions; NULL when there is no HOME. */
const char *trace_dir(void);

/* The file name for a session: <dir>/<pid>-<epoch>.jsonl, appended to out.
   Pure, so the naming can be pinned without touching the filesystem. */
void trace_path(buf *out, const char *dir, long pid, long epoch);

/* One request's worth of measured numbers, plus the shape of the context it
   was sent against. kind is "request" today; other kinds are reserved. */
typedef struct {
  const char *kind;
  int turn;      /* 1-based user turn */
  int iter;      /* tool iteration within the turn */
  long ptok;     /* prompt tokens the provider billed */
  long cached;   /* of ptok, how many hit the cache */
  long ctok;     /* completion (output) tokens */
  long rtok;     /* reasoning tokens */
  double cost;   /* USD, as reported */
  double ttft;   /* first-token lag, seconds */
  double tok_s;  /* generation speed */
  int nmsgs;     /* messages in the request */
  int dropped;   /* whole turns dropped by eviction before this request */
  int tools;     /* tool calls issued by this request */
} TraceRec;

/* Emit one record as a single JSON object line to f. Pure: the tests write
   to a tmpfile and read the line back. */
void trace_rec(FILE *f, const TraceRec *r);

/* Session lifecycle. trace_begin resolves the path, makes the directory, and
   opens the file for append; a second call or a disabled trace is a no-op. */
void trace_begin(void);
int trace_active(void);
const char *trace_name(void);            /* the open file's path, "" when off */
void trace_write(const TraceRec *r);     /* one line, if a trace is open */
void trace_close(void);

#endif
