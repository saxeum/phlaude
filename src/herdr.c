/* herdr.c -- the herdr tool: a thin front end to whichever Herdr wraps us.

   We register herdr as its own tool (rather than leaving it to the bash tool
   as a PATH helper) because a "no one told me to" capability the model only
   meets as prose gets forgotten: it flails in thinking instead of reaching for
   it. A schema entry is sampled every turn, so the tool is discoverable.

   Two products share the name (see backend.h): the Herdr CLI (`herdr`, panes
   and agents over a socket) and the native desktop app (herdr-app + herdr-core
   `hc`). backend() tells us which one surrounds this agent; the tool drives
   that one. The grammar is shared, but a native call runs either
   `herdr-app do ...` (app commands like space.new/pane.split) or `hc ...`
   (terminals: read/send/run), chosen per call in herdr_program_argv.

   The implementation stays deliberately dumb: split the model's command line
   into tokens and execvp the chosen program, so text headed for a pane is
   never re-parsed by a shell and never needs quoting. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "herdr.h"
#include "bash.h"
#include "json.h"
#include "util.h"

/* Pull one line's worth of tokens out of  from  into a freshly grown vector.
   Quoting rules (only what the model realistically emits): double quotes let
   text contain spaces; a backslash escapes the next character outside single
   quotes. No variable expansion, globbing or operators -- this is an argv
   splitter, not a shell. Returns the token count. */
static int tokenize(const char *from, char ***out) {
  char **argv = NULL;
  int n = 0, cap = 0;
#define PUSH(tok)                                                        \
  do {                                                                   \
    if (n + 2 > cap) { cap = cap ? cap * 2 : 8;                          \
      argv = realloc(argv, (size_t)cap * sizeof *argv);                  \
      if (!argv) die("out of memory"); }                                 \
    argv[n++] = (tok);                                                   \
  } while (0)

  const char *p = from;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (!*p) break;
    buf tok = {0};
    int in_s = 0, in_d = 0;
    while (*p) {
      char c = *p;
      if (!in_s && c == '\\' && p[1]) { buf_addc(&tok, p[1]); p += 2; continue; }
      if (c == '\'' && !in_d) { in_s = !in_s; p++; continue; }
      if (c == '"' && !in_s) { in_d = !in_d; p++; continue; }
      if (!in_s && !in_d && (c == ' ' || c == '\t' || c == '\n' || c == '\r'))
        break;
      buf_addc(&tok, c);
      p++;
    }
    PUSH(tok.p ? tok.p : xstrdup(""));
#undef PUSH
  }
  if (argv) argv[n] = NULL; /* PUSH reserved the slot */
  *out = argv;
  return n;
}

int split_argv(const char *line, char ***out) { return tokenize(line, out); }

void argv_free(char **argv) {
  if (!argv) return;
  for (int i = 0; argv[i]; i++) free(argv[i]);
  free(argv);
}

/* Would a shell running `pane <x>` or `agent <x>` pre-interpret <sub> as a
   command name (writing/acting on the pane), or as something to type into the
   pane? Herdr has no "pane send <text>" form, so when <sub> is not one of
   these verbs the token was meant for the shell to run. */
static int is_verb(const char *sub) {
  static const char *verbs[] = {
      "list", "split", "run", "read", "current", "get", "focus", "resize",
      "zoom", "rename", "close", "move", "swap", "neighbor", "edges", "input",
      "layout", "process-info", "prompt",                                    /* pane / agent share run/read/rename/... */
      "send-keys", "send-text", "wait", "wait-output", "start", "attach", "explain",
      "report-agent", NULL};
  for (int i = 0; verbs[i]; i++)
    if (!strcmp(sub, verbs[i])) return 1;
  return 0;
}

int parse_herdr_args(const char *json, HerdrArgs *a) {
  const char *v;
  size_t n;
  memset(a, 0, sizeof *a);
  a->async_ms = 120000;
  if (!jfield(json, "\"command\":", &v, &n)) return 0;
  buf b = {0};
  jdec(&b, v, n);
  if (!b.p || !b.n) { buf_free(&b); return 0; }

  char **toks = NULL;
  int nt = tokenize(b.p, &toks);
  buf_free(&b);
  if (nt == 0) { argv_free(toks); return 0; }

  /* Safety: complete a bare "pane"/"agent" verb with the shell's `run`, so a
     model that thinks in bash (`herdr pane echo hi`) still runs the command
     in the pane instead of being rejected. */
  if (nt >= 2 && (!strcmp(toks[0], "pane") || !strcmp(toks[0], "agent")) &&
      !is_verb(toks[1])) {
    char **g = calloc((size_t)nt + 2, sizeof *g);
    if (!g) die("out of memory");
    g[0] = toks[0];
    g[1] = xstrdup("run");
    for (int i = 1; i < nt; i++) g[i + 1] = toks[i];
    g[nt + 1] = NULL;
    free(toks); /* the strings moved into g */
    toks = g;
    nt++;
  }

  /* prepend the program name: ["herdr", token, ...] */
  char **argv = calloc((size_t)nt + 2, sizeof *argv);
  if (!argv) die("out of memory");
  argv[0] = xstrdup("herdr");
  for (int i = 0; i < nt; i++) argv[i + 1] = toks[i];
  argv[nt + 1] = NULL;
  free(toks);

  a->argv = argv;
  a->argc = nt; /* tokens after "herdr", for the log line */
  const char *dv;
  size_t dn;
  if (jfield(json, "\"description\":", &dv, &dn)) {
    buf d = {0};
    jdec(&d, dv, dn);
    a->desc = d.p;
  }
  const char *ap = jkey(json, "\"async_after_ms\":");
  if (ap) a->async_ms = strtol(ap, NULL, 10);
  return 1;
}

void herdr_args_free(HerdrArgs *a) {
  argv_free(a->argv);
  free(a->desc);
  memset(a, 0, sizeof *a);
}

/* App (window) commands in the native app: driven as `herdr-app do <cmd>`.
   herdr-core verbs (read/send/run/wait/ls/get/kill/...) run as plain `hc`. */
static int is_app_command(const char *sub) {
  static const char *cmds[] = {
      "space.new", "space.close", "space.rename", "space.move", "space.select",
      "space.next", "space.prev",
      "tab.new", "tab.close", "tab.rename", "tab.move", "tab.select",
      "tab.settle", "tab.unsettle", "tab.next", "tab.prev",
      "pane.split", "pane.close", "pane.zoom", "pane.rename", "pane.focus",
      "pane.go", "pane.resize", "pane.swap",
      "terminal.open", "terminal.keep", "terminal.park", "terminal.right_click",
      "terminal.pin", "terminal.kill", "terminal.peek", "terminal.show",
      "terminal.select_all", "terminal.select", "terminal.adjust_selection",
      "terminal.clear_selection", "terminal.copy", "terminal.scroll",
      "terminal.send_key", "terminal.paste", "terminal.paste_image",
      "terminal.search",
      "agent.focus", "agent.next", "agent.prev", "agent.select",
      "layout.switch", "layout.clone", "layout.set", "layout.toggle",
      "layout.show", "layout.hide", "layout.resize", "layout.select",
      "layout.reset",
      "mod.open", "mod.clone", "overlay.close",
      "app.help", "app.welcome", "app.whats_new", "app.feedback",
      "app.palette", "app.settings", "app.check_updates", "app.download_update",
      "app.update_core", "app.reset", "app.theme", "app.zoom_in", "app.zoom_out",
      "app.zoom_reset", "app.update", "app.restart", "app.quit", "app.hide",
      "app.hide_others", "app.show_all",
      "window.close", "window.minimize", "window.maximize",
      NULL};
  for (int i = 0; cmds[i]; i++)
    if (!strcmp(sub, cmds[i])) return 1;
  return 0;
}

/* For a native call, map ["herdr", token, ...] to the program to exec:
     - app command  -> ["herdr-app", "do", token, ...]
     - anything else -> ["hc", token, ...]   (herdr-core terminals/agents)
   For the CLI it is a copy of the input. The returned vector is freshly
   allocated (caller frees with argv_free); the input is left intact. */
char **herdr_program_argv(Backend b, char **argv) {
  int n = 0;
  while (argv[n]) n++; /* n >= 1: argv[0] is the placeholder program name */
  const char *prog = NULL;
  int do_cmd = 0;
  if (b == BK_NATIVE) {
    if (n >= 2 && is_app_command(argv[1])) {
      prog = "herdr-app";
      do_cmd = 1;
    } else {
      prog = "hc";
    }
  } else {
    prog = "herdr";
  }
  char **g = calloc((size_t)n + (do_cmd ? 3 : 2), sizeof *g);
  if (!g) die("out of memory");
  int k = 0;
  g[k++] = xstrdup(prog);
  if (do_cmd) g[k++] = xstrdup("do");
  for (int i = 1; i < n; i++) g[k++] = xstrdup(argv[i]); /* skip placeholder */
  g[k] = NULL;
  return g;
}

/* Run the tool call's argv as the active backend's program, echo live,
   head/tail into out. Same contract as run_bash, including ESC. */
int run_herdr(Backend b, char *const argv[], long async_ms, const char *logpath,
              buf *out) {
  char **prog = herdr_program_argv(b, (char **)argv);
  int rc = run_program(prog, 0, async_ms, logpath, out);
  argv_free(prog);
  return rc;
}

const char *herdr_tool_desc_b(Backend b) {
  if (b == BK_NATIVE)
    return "Drive the Herdr desktop app around you: inspect and control the "
           "person's spaces, tabs and panes (herdr-app), and run, read, "
           "message and wait on terminals and agents (herdr-core `hc`). Pass "
           "the subcommand as `command`. Window/layout commands use the app "
           "grammar, e.g. \"space.new --name api --folder /path\", "
           "\"tab.new --name fix\", \"pane.split --direction right\", "
           "\"agent.focus --terminal t7\"; terminal/agent work uses the core "
           "grammar, e.g. \"ls\", \"run --bg claude\", \"read <terminal>\", "
           "\"send <terminal> \\\"do X\\\"\", \"wait <terminal>\". A command "
           "starting with `space.`, `tab.`, `pane.`, `agent.`, `layout.`, "
           "`mod.` or `app.` is run through `herdr-app do`. There is no shell: "
           "the line is split into arguments as-is, so wrap text bound for a "
           "terminal in double quotes. Prefer this over bash for panes or "
           "agents; use bash for ordinary shell commands.";
  return "Drive the Herdr terminal workspace manager: inspect and control "
         "panes, agents, tabs, workspaces and saved SSH machines in a running "
         "Herdr session. Pass the Herdr subcommand as `command`, e.g. "
         "\"pane list\", \"pane read w1:p2 --lines 50\", "
         "\"pane run w1:p2 \\\"npm test\\\"\", \"agent prompt reviewer "
         "\\\"review this\\\"\", or \"workspace create --label api\". "
         "There is no shell: the command line is split into arguments as-is, "
         "so wrap any text bound for a pane or agent in double quotes. "
         "A bare \"pane <cmd>\" is completed to \"pane run <cmd>\". "
         "Prefer this tool over bash whenever the task involves panes or "
         "agents; use bash for ordinary shell commands.";
}

void herdr_tool_params_b(buf *out, Backend b) {
  const char *ex = (b == BK_NATIVE)
      ? "\"The Herdr command, without a leading program: an herdr-app window "
        "command such as `space.new --name api`, or an herdr-core terminal "
        "command such as `read t3j` or `run \\\"npm test\\\"`.\""
      : "\"The Herdr command, without the leading `herdr`: a subcommand and "
        "its arguments, e.g. `pane list` or `agent prompt reviewer "
        "\\\"check the diff\\\"`.\"";
  buf_adds(out, "{\"type\":\"object\",\"properties\":{");
  buf_adds(out, "\"command\":{\"type\":\"string\",\"description\":");
  buf_adds(out, ex);
  buf_adds(out, "},");
  buf_adds(out, "\"description\":{\"type\":\"string\",\"description\":");
  buf_adds(out, "\"Short summary of what the command does.\"},");
  buf_adds(out, "\"async_after_ms\":{\"type\":\"integer\",\"description\":");
  buf_adds(out, "\"Move the command to the background if it is still running ");
  buf_adds(out, "after this many milliseconds (default 120000).\"}},");
  buf_adds(out, "\"required\":[\"command\",\"description\"],");
  buf_adds(out, "\"additionalProperties\":false}");
}
