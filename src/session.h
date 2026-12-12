/* session.h -- the session identity phlaude-code reports to Herdr and keeps
   on disk.

   A session is a 128-bit id rendered as 32 lowercase hex characters (the
   same shape as a UUID's digits with the dashes dropped, so it is a UUID in
   everything but punctuation). It is generated from the OS CSPRNG at first
   start and reused when the process is restored: $CHAT_SESSION_ID or
   `--resume <id>` seeds it, so a Herdr restore comes back as the same
   session.

   The id is recorded in a small JSON file under $CHAT_TRACE_DIR (or
   ~/.chat/sessions) named <id>.json, so a human can inspect past sessions:
   when each started, in which directory. */
#ifndef CHAT_SESSION_H
#define CHAT_SESSION_H

/* The directory session files go to (same base as traces). NULL when there
   is no HOME. Pure. */
const char *session_dir(void);

/* The file name for an id: <dir>/<id>.json, appended to out. Pure. */
void session_path(char *out, size_t cap, const char *dir, const char *id);

/* Open (or create) the session. want is $CHAT_SESSION_ID or `--resume`'s
   argument, or NULL for a fresh id. Sets the id, marks whether it was
   restored, and writes <id>.json (creating the directory). Call once, early,
   before anything reports to Herdr. */
void session_open(const char *want);

/* The active session id ("" before session_open). */
const char *session_id(void);

/* 1 when session_open reused an id supplied by the user rather than minting. */
int session_restored(void);

#endif
