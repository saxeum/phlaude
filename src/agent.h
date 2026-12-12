/* agent.h -- make phlaude-code a first-class Herdr agent.

   Two Herdr products wrap us, and each learns an agent's state differently:

     - the Herdr CLI multiplexer picks it up from
       `herdr pane report-agent <pane> --source ... --state ...`, a socket
       call (see the CLI docs, "Add Herdr support to your agent");
     - the native app (herdr-app + herdr-core) reads the program-status
       protocol, OSC 7501, straight off the terminal.

   Either way we report the same three states -- working, blocked, idle --
   plus our session id so the pane comes back as the same session after a
   restore. Reporting is fire-and-forget and silent outside Herdr. */
#ifndef CHAT_AGENT_H
#define CHAT_AGENT_H

#include "backend.h"
#include "util.h"

/* Adopt this pane as an agent named `phlaude`. Publishes the session id and
   reports the initial idle state. No-op outside Herdr (backend()==BK_NONE). */
void agent_begin(void);

/* Report a state change (and republish the resume command). `state` is
   "working", "blocked", or "idle"; `message` may be NULL. Non-blocking. */
void agent_state(const char *state, const char *message);

/* Report done: the native app has a distinct "finished while you weren't
   looking" state, so it stays `done` until looked at. The CLI has no `done`
   report, so it releases the pane instead. */
void agent_done(void);

/* Release the pane: called when phlaude-code really exits (not on suspend or
   a mid-session reset). No-op outside Herdr. */
void agent_release(void);

/* --- pure encoders, exposed for tests (no tty, no fork) --- */

/* Append the OSC 7501 program-status sequence for a state report to out.
   `kind` and `message` may be NULL/empty. Pure. */
void agent_osc_status(buf *out, const char *state, const char *kind,
                      const char *message);

/* Append the OSC 7577 program-resume sequence (carrying `self --resume sid`),
   authenticated with `token`, to out. Returns 0 on success, -1 when the
   report cannot be built (no program, id, or token). Pure. */
int agent_osc_resume(buf *out, const char *self, const char *sid,
                     const char *token, long pid, long now);

/* Standard-alphabet base64 of s[0,n) into out. Pure. */
void agent_b64(buf *out, const char *s, size_t n);

#endif
