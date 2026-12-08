/* panes.c -- the experimental Herdr pane view: reasoning and tool output each
   stream into their own pane beside the conversation.

   chat keeps the transcript (prompt, footer, the answer) and pushes decoded
   reasoning to a top-right pane and live command output to a bottom-right
   pane. Each pane is a shell `cat` reading a FIFO; chat holds the write end.
   Both splits are made with --pane <id>, which (verified against herdr 0.9.5)
   leaves focus in the conversation pane. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "panes.h"
#include "util.h"

static int g_active;
static int g_tool_fd = -1;  /* write: live command output  -> bottom pane */
static int g_think_fd = -1; /* write: decoded reasoning    -> top pane    */
static char g_fifo_think[256];
static char g_fifo_tool[256];
static char g_pane_top[64];
static char g_pane_bottom[64];

/* Run `herdr <argv...>` (NULL-terminated) with stdout captured into out.
   Returns 0 if it exited 0. */
static int herdr_capture(char *const argv[], buf *out) {
  int fds[2];
  if (pipe(fds) < 0) return -1;
  pid_t p = fork();
  if (p < 0) {
    close(fds[0]);
    close(fds[1]);
    return -1;
  }
  if (p == 0) {
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      dup2(devnull, 0);
      close(devnull);
    }
    dup2(fds[1], 1);
    close(fds[0]);
    close(fds[1]);
    execvp("herdr", argv);
    _exit(127);
  }
  close(fds[1]);
  char b[4096];
  ssize_t r;
  while ((r = read(fds[0], b, sizeof b)) > 0) buf_add(out, b, (size_t)r);
  close(fds[0]);
  int status = 0;
  waitpid(p, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
  return 0;
}

int herdr_parse_pane_id(const char *json, char *out, size_t cap) {
  const char *p = strstr(json, "\"pane_id\":");
  if (!p) return -1;
  p += strlen("\"pane_id\":");
  while (*p == ' ') p++;
  if (*p != '"') return -1;
  p++;
  const char *e = strchr(p, '"');
  if (!e || e == p) return -1;
  size_t len = (size_t)(e - p);
  if (len >= cap) return -1;
  memcpy(out, p, len);
  out[len] = 0;
  return 0;
}

/* Open the write end of a FIFO, retrying briefly while the pane's `cat` comes
   up. Switches to blocking mode on success so partial writes are handled by
   the kernel rather than dropped. */
static int open_write(const char *fifo) {
  int fd = -1;
  for (int i = 0; i < 100 && fd < 0; i++) {
    fd = open(fifo, O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
      struct timespec ts = {0, 30 * 1000 * 1000};
      nanosleep(&ts, NULL);
    }
  }
  if (fd < 0) return -1;
  int fl = fcntl(fd, F_GETFL);
  if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
  return fd;
}

int panes_active(void) { return g_active; }

/* A prompt flag the turn loop toggles: at the prompt the terminal owns the
   line editor (cooked reads); once a turn starts, chat takes the keyboard
   back so a wedged tool can still be interrupted. */
static int g_prompt;
int panes_prompt(void) { return g_active && g_prompt; }
void panes_prompt_set(int on) { g_prompt = on; }

void panes_tool(const char *s, size_t n) {
  if (g_tool_fd < 0) return;
  ssize_t w = write(g_tool_fd, s, n);
  (void)w;
}

void panes_think(const char *s, size_t n) {
  if (g_think_fd < 0) return;
  ssize_t w = write(g_think_fd, s, n);
  (void)w;
}

/* Split `from` and return the new pane id in out. */
static int split(char *const from, const char *direction, const char *ratio,
                 char *out, size_t cap) {
  buf j = {0};
  char *argv[] = {"herdr", "pane", "split", "--pane", from, "--direction",
                  (char *)direction, "--ratio", (char *)ratio, NULL};
  int rc = herdr_capture(argv, &j);
  if (rc == 0) rc = herdr_parse_pane_id(j.p ? j.p : "", out, cap);
  buf_free(&j);
  return rc;
}

/* Point a pane's shell at a FIFO: type `/bin/cat <fifo>` into it. Past the
   shell so the typeahead echo and job-control notices are just `$ /bin/cat ...`
   and EOF is the only thing that ends it. Absolute path: `cat` may be a
   shadowing function or alias in the user's rc, which would not read the FIFO. */
static void run_cat(const char *pane, const char *fifo) {
  buf t = {0};
  char *argv[] = {"herdr", "pane", "run", (char *)pane, "/bin/cat", (char *)fifo,
                  NULL};
  herdr_capture(argv, &t);
  buf_free(&t);
}

/* Give a pane a label so a stray one is identifiable after a hard kill. */
static void rename_pane(const char *pane, const char *label) {
  buf t = {0};
  char *argv[] = {"herdr", "pane", "rename", (char *)pane, (char *)label, NULL};
  herdr_capture(argv, &t);
  buf_free(&t);
}

static void close_pane(const char *pane) {
  buf t = {0};
  char *argv[] = {"herdr", "pane", "close", (char *)pane, NULL};
  herdr_capture(argv, &t);
  buf_free(&t);
}

static void teardown_fifos(void) {
  if (g_fifo_think[0]) unlink(g_fifo_think);
  if (g_fifo_tool[0]) unlink(g_fifo_tool);
  g_fifo_think[0] = 0;
  g_fifo_tool[0] = 0;
}

/* Are we inside a Herdr pane? 0.9.5 exports HERDR_ENV=1 and
   TERM_PROGRAM=herdr but leaves HERDR itself unset, so check the marker that
   is actually there rather than a bare HERDR. */
static int in_herdr(void) {
  const char *e = getenv("HERDR_ENV");
  if (e && e[0] && e[0] != '0') return 1;
  const char *t = getenv("TERM_PROGRAM");
  return t && !strcmp(t, "herdr");
}

int panes_init(void) {
  if (!in_herdr()) return 0;

  snprintf(g_fifo_think, sizeof g_fifo_think, "/tmp/chat-panes-%d.think",
           (int)getpid());
  snprintf(g_fifo_tool, sizeof g_fifo_tool, "/tmp/chat-panes-%d.tool",
           (int)getpid());
  unlink(g_fifo_think); /* a fifo left by a pid-reused crash must not linger */
  unlink(g_fifo_tool);
  if (mkfifo(g_fifo_think, 0600) < 0 || mkfifo(g_fifo_tool, 0600) < 0) {
    teardown_fifos();
    return 0;
  }

  buf cur = {0};
  char *argv_cur[] = {"herdr", "pane", "current", NULL};
  char self[64];
  if (herdr_capture(argv_cur, &cur) < 0 ||
      herdr_parse_pane_id(cur.p ? cur.p : "", self, sizeof self) < 0) {
    buf_free(&cur);
    teardown_fifos();
    return 0;
  }
  buf_free(&cur);

  if (split(self, "right", "0.62", g_pane_top, sizeof g_pane_top) < 0) {
    teardown_fifos();
    return 0;
  }
  if (split(g_pane_top, "down", "0.5", g_pane_bottom, sizeof g_pane_bottom) < 0) {
    close_pane(g_pane_top);
    teardown_fifos();
    return 0;
  }

  rename_pane(g_pane_top, "chat: reasoning");
  rename_pane(g_pane_bottom, "chat: tool");
  run_cat(g_pane_top, g_fifo_think);
  run_cat(g_pane_bottom, g_fifo_tool);
  g_think_fd = open_write(g_fifo_think);
  g_tool_fd = open_write(g_fifo_tool);
  if (g_think_fd < 0 || g_tool_fd < 0) {
    panes_close();
    return 0;
  }
  g_active = 1;
  g_prompt = 1; /* the first thing after init is the prompt, not a turn */
  return 1;
}

void panes_close(void) {
  g_active = 0;
  /* EOF both readers, then take the panes down; their shells exit on EOF. */
  if (g_tool_fd >= 0) close(g_tool_fd);
  g_tool_fd = -1;
  if (g_think_fd >= 0) close(g_think_fd);
  g_think_fd = -1;
  if (g_pane_bottom[0]) close_pane(g_pane_bottom);
  if (g_pane_top[0]) close_pane(g_pane_top);
  g_pane_bottom[0] = 0;
  g_pane_top[0] = 0;
  teardown_fifos();
}
