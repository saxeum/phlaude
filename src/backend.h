/* backend.h -- which Herdr is this agent running inside?

   Two products share the name "Herdr":

     - the Herdr CLI multiplexer (`herdr` + `herdr server`), whose socket
       lives under ~/.config/herdr and stamps HERDR_ENV/HERDR_PANE_ID into
       every pane it spawns;
     - the native desktop app (`herdr-app`) backed by herdr-core (`hc`),
       whose terminals carry HC_TERMINAL_ID/HC_TERMINAL_SOCKET.

   The `herdr` tool speaks one or the other. We detect the enclosing one from
   the environment (never by probing PATH -- both are installed here) instead
   of hardwiring the CLI. */
#ifndef CHAT_BACKEND_H
#define CHAT_BACKEND_H

typedef enum {
  BK_NONE = 0, /* no Herdr around us: do not advertise the herdr tool */
  BK_CLI,      /* inside a `herdr` CLI pane: drive `herdr` */
  BK_NATIVE    /* inside the desktop app: drive `hc` and `herdr-app` */
} Backend;

/* Pure: read the environment. Exposed for tests. */
Backend backend_from_env(void);

/* The active backend: the forced one if backend_force was called, else
   backend_from_env(). Read per call so a test or a wrapper can change it. */
Backend backend(void);

/* Force a backend regardless of the environment (tests, or a future flag). */
void backend_force(Backend b);

/* "cli" / "native" / "none": a stable name for logs and the system prompt. */
const char *backend_name(Backend b);

#endif
