/* pty_history.c -- an end-to-end check that Up/Down walk the prompt history
   in the real `chat` binary, pane view included. `make test-pty` builds and
   runs it; it is kept out of tests/test.c, which promises unit-only tests
   (no terminal, no fork).

   The pane view is only entered from inside Herdr, so the test puts a stub
   `herdr` first on PATH: it answers the two queries panes_init makes and
   starts the FIFO readers, which is all chat needs. The turns themselves are
   never run -- the two recorded lines are commands handled locally (/context,
   /reset), so the session is offline and deterministic while still going
   through the same hist_push() the lines "one"/"two" would.

   With the fix, Up/Up recall /reset then /context and Down returns to /reset.
   Against the pre-fix binary the pane prompt read cooked lines, so the arrows
   echoed as raw `^[[A` and nothing was recalled: this test fails there. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BIN "chat"
#define ARROW_UP "\033[A"
#define ARROW_DOWN "\033[B"
#define ARROW_LEFT "\033[D"
#define ARROW_RIGHT "\033[C"
#define HOME "\033[H"
#define END "\033[F"
#define BACKSPACE "\177"

static int fails;

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Read everything available on fd for `dur` seconds into buf (appending). */
static void pump(int fd, double dur, char *buf, size_t cap) {
  double end = now_s() + dur;
  while (now_s() < end) {
    struct timeval tv = {0, 50000};
    fd_set r;
    FD_ZERO(&r);
    FD_SET(fd, &r);
    if (select(fd + 1, &r, NULL, NULL, &tv) <= 0) continue;
    char tmp[4096];
    ssize_t n = read(fd, tmp, sizeof tmp);
    if (n <= 0) return;
    size_t len = strlen(buf);
    if (len + (size_t)n < cap) {
      memcpy(buf + len, tmp, (size_t)n);
      buf[len + (size_t)n] = 0;
    }
  }
}

/* Read until output has been quiet for `quiet` seconds (the prompt settled). */
static void settle(int fd, char *buf, size_t cap, double quiet, double cap_s) {
  double end = now_s() + cap_s, last = now_s();
  while (now_s() < end) {
    size_t before = strlen(buf);
    pump(fd, 0.1, buf, cap);
    if (strlen(buf) != before)
      last = now_s();
    else if (now_s() - last >= quiet)
      return;
  }
}

/* Write the herdr stub into dir and make it executable. */
static int write_stub(const char *dir) {
  char path[512];
  snprintf(path, sizeof path, "%s/herdr", dir);
  FILE *f = fopen(path, "w");
  if (!f) return -1;
  fputs("#!/usr/bin/env bash\n"
        "case \"$1 $2\" in\n"
        "  \"pane current\") printf '{\"pane_id\":\"wQ:self\"}\\n' ;;\n"
        "  \"pane split\")   printf '{\"pane_id\":\"wQ:new-%s\"}\\n' \"$RANDOM\" ;;\n"
        "  \"pane run\")     shift 3; setsid \"$@\" >/dev/null 2>&1 <&0 & "
        "disown; exit 0 ;;\n"
        "  *) : ;;\n"
        "esac\n",
        f);
  fclose(f);
  return chmod(path, 0755);
}

/* Type a line wider than the terminal and scan the output for the caret's
   CUP. The editor scrolls a long line horizontally so it stays on one row;
   the caret column must therefore stay within the width. Before the fix the
   line wrapped, which scrolled the pinned scroll region (smearing the "> "
   prompt over the transcript) and drove the caret column off the edge. The
   pty is opened 40 columns wide, so a CUP column > 40 is the failure. */
static int long_line_in_bounds(const char *stubdir) {
  struct winsize ws = {0};
  ws.ws_row = 24;
  ws.ws_col = 40;
  int master;
  pid_t p = forkpty(&master, NULL, NULL, &ws);
  if (p < 0) {
    perror("forkpty");
    return 0;
  }
  if (p == 0) {
    char path[1024];
    snprintf(path, sizeof path, "PATH=%s:%s", stubdir, getenv("PATH"));
    putenv(path);
    putenv("HERDR_ENV=1");
    putenv("TERM=xterm");
    putenv("OPENROUTER_API_KEY=sk-test-not-used");
    execl(BIN, BIN, "--panes", (char *)NULL);
    _exit(127);
  }
  static char buf[65536];
  buf[0] = 0;
  settle(master, buf, sizeof buf, 0.5, 8.0);   /* boot */
  buf[0] = 0;                                  /* watch only the typing */
  for (int i = 0; i < 100; i++) {              /* far wider than 40 cols */
    char c = (char)('a' + i % 26);
    (void)!write(master, &c, 1);
  }
  pump(master, 0.8, buf, sizeof buf);

  int ok = 1;
  for (char *q = buf; (q = strstr(q, "\033[")) != NULL; ) {
    q += 2;
    char *end;
    long row = strtol(q, &end, 10);
    (void)row;
    if (*end == ';') {
      long col = strtol(end + 1, &end, 10);
      /* 0-based: the last valid column is width-1, so == width is off-edge */
      if (*end == 'H' && col >= ws.ws_col) ok = 0;
    }
  }

  buf[0] = 0;
  (void)!write(master, "\025", 1);             /* ^U: clear the line */
  usleep(100000);
  (void)!write(master, "exit\n", 5);
  settle(master, buf, sizeof buf, 0.4, 5.0);
  int status = 0;
  for (int i = 0; i < 50 && waitpid(p, &status, WNOHANG) == 0; i++)
    usleep(100000);
  if (!WIFEXITED(status)) {
    kill(p, SIGTERM);
    waitpid(p, NULL, 0);
  }
  close(master);
  return ok;
}

/* One pty case: optionally seed /context then /reset (the history tests need
   it; the editing tests do not), then send `keys`, and return 1 if `want`
   shows up in the stream after the keys. */
static int navigates(const char *keys, const char *want, const char *stubdir,
                     int seed) {
  int master;
  pid_t p = forkpty(&master, NULL, NULL, NULL);
  if (p < 0) {
    perror("forkpty");
    return 0;
  }
  if (p == 0) {
    char path[1024];
    snprintf(path, sizeof path, "PATH=%s:%s", stubdir, getenv("PATH"));
    putenv(path);
    putenv("HERDR_ENV=1");
    putenv("TERM=xterm");
    putenv("OPENROUTER_API_KEY=sk-test-not-used");
    execl(BIN, BIN, "--panes", (char *)NULL);
    _exit(127);
  }
  static char buf[65536];
  buf[0] = 0;
  settle(master, buf, sizeof buf, 0.5, 8.0);           /* boot */
  if (seed) {
    (void)!write(master, "/context\n", 9);
    settle(master, buf, sizeof buf, 0.5, 8.0);
    (void)!write(master, "/reset\n", 7);
    settle(master, buf, sizeof buf, 0.5, 8.0);
  }
  buf[0] = 0;                                          /* watch only the recall */
  (void)!write(master, keys, strlen(keys));
  pump(master, 0.6, buf, sizeof buf);
  int hit = strstr(buf, want) != NULL;
  /* Leave through the front door, not a signal: an `exit` line lets chat run
     its atexit handler, which unlinks both FIFOs and lets the pane `cat`s see
     EOF. SIGTERM would skip that and strand the readers. Clear the recalled
     line first (^U), or "exit" appends to it and starts a network turn. */
  buf[0] = 0;
  (void)!write(master, "\025", 1);                    /* ^U: empty the line */
  usleep(100000);
  (void)!write(master, "exit\n", 5);
  settle(master, buf, sizeof buf, 0.4, 5.0);
  int status = 0;
  for (int i = 0; i < 50 && waitpid(p, &status, WNOHANG) == 0; i++)
    usleep(100000);
  if (!WIFEXITED(status)) {
    kill(p, SIGTERM);
    waitpid(p, NULL, 0);
  }
  close(master);
  return hit;
}

int main(void) {
  char stubdir[] = "/tmp/chat-pty-stub-XXXXXX";
  if (!mkdtemp(stubdir) || write_stub(stubdir) < 0) {
    perror("stub");
    return 1;
  }

  /* Up once: the newest line. */
  if (!navigates(ARROW_UP, "/reset", stubdir, 1)) {
    fprintf(stderr, "FAIL Up once should recall /reset\n");
    fails++;
  }
  /* Up twice: the one before it. */
  if (!navigates(ARROW_UP ARROW_UP, "/context", stubdir, 1)) {
    fprintf(stderr, "FAIL Up twice should recall /context\n");
    fails++;
  }
  /* Up, Up, Down: forward again to the newest. */
  if (!navigates(ARROW_UP ARROW_UP ARROW_DOWN, "/reset", stubdir, 1)) {
    fprintf(stderr, "FAIL Up Up Down should return to /reset\n");
    fails++;
  }

  /* The regression the review caught: the old pane prompt read cooked lines
     through the terminal's line editor, which gave Left/Right; routing the
     prompt through chat's own editor dropped them. These three drive the
     caret by hand and fail if Left/Right/Home/End stop working. */
  /* Right then Left then insert: "XZ", Left, "Y" -> "XYZ" (already rightmost). */
  if (!navigates("XZ" ARROW_LEFT "Y", "XYZ", stubdir, 0)) {
    fprintf(stderr, "FAIL Left should move the caret back before insert\n");
    fails++;
  }
  /* Insert in the middle with Home: "bc", Home, "a" -> "abc". */
  if (!navigates("bc" HOME "a", "abc", stubdir, 0)) {
    fprintf(stderr, "FAIL Home should park the caret at the start\n");
    fails++;
  }
  /* Mid-line backspace: "XYZ", Left, backspace deletes Y -> "XZ". */
  if (!navigates("XYZ" ARROW_LEFT BACKSPACE, "XZ", stubdir, 0)) {
    fprintf(stderr, "FAIL backspace should delete left of the caret\n");
    fails++;
  }
  /* Right walks forward again: "XZ", Left, Right puts the caret back at the
     end, so "Y" lands last -> "XZY". */
  if (!navigates("XZ" ARROW_LEFT ARROW_RIGHT "Y", "XZY", stubdir, 0)) {
    fprintf(stderr, "FAIL Right should move the caret forward\n");
    fails++;
  }

  /* A prompt wider than the terminal must not wrap the prompt row. */
  if (!long_line_in_bounds(stubdir)) {
    fprintf(stderr, "FAIL a long prompt must keep the caret within the width\n");
    fails++;
  }

  char rm[128];
  snprintf(rm, sizeof rm, "%s/herdr", stubdir);
  unlink(rm);
  rmdir(stubdir);

  if (fails) {
    printf("%d pty check(s) failed\n", fails);
    return 1;
  }
  printf("pty history checks passed\n");
  return 0;
}
