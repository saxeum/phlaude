/* backend.c -- environment detection for the herdr tool. See backend.h. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "backend.h"

static int g_forced = -1; /* -1: follow the environment */

Backend backend_from_env(void) {
  /* The CLI stamps HERDR_ENV=1 into each pane it manages; HERDR_PANE_ID is a
     belt-and-braces signal if a wrapper scrubbed the first. */
  const char *cli = getenv("HERDR_ENV");
  const char *cli_pane = getenv("HERDR_PANE_ID");
  if ((cli && *cli && strcmp(cli, "0")) || (cli_pane && *cli_pane))
    return BK_CLI;

  /* herdr-core gives each of its terminals an address and a socket. */
  const char *hc = getenv("HC_TERMINAL_ID");
  const char *hc_sock = getenv("HC_TERMINAL_SOCKET");
  if ((hc && *hc) || (hc_sock && *hc_sock))
    return BK_NATIVE;

  return BK_NONE;
}

Backend backend(void) {
  if (g_forced >= 0) return (Backend)g_forced;
  return backend_from_env();
}

void backend_force(Backend b) { g_forced = (int)b; }

const char *backend_name(Backend b) {
  switch (b) {
    case BK_CLI:    return "cli";
    case BK_NATIVE: return "native";
    default:        return "none";
  }
}
