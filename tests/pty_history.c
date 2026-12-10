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
#define BP_BEGIN "\033[200~"
#define BP_END "\033[201~"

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

/* Type `n` copies of `glyph` -- wider than the terminal -- and check that the
   prompt wrapped over more than `span` rows, all fully within the width. The
   pty is 40 columns. Before the wrap fix the line scrolled horizontally on a
   single row; today the block spans several rows (each addressed by a CUP).
   `caret` > 0 is the 1-based column the caret must be parked at last: for a
   wide glyph that is what proves each one was counted as two columns. */
static int long_line_wraps(const char *stubdir, const char *glyph, int n,
                           int span, long caret) {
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
    putenv("LC_ALL=C.UTF-8"); /* wcwidth knows wide glyphs only under UTF-8 */
    putenv("OPENROUTER_API_KEY=sk-test-not-used");
    execl(BIN, BIN, "--panes", (char *)NULL);
    _exit(127);
  }
  static char buf[65536];
  buf[0] = 0;
  settle(master, buf, sizeof buf, 0.5, 8.0);   /* boot */
  buf[0] = 0;                                  /* watch only the typing */
  for (int i = 0; i < n; i++)                  /* far wider than 40 cols */
    (void)!write(master, glyph, strlen(glyph));
  pump(master, 0.8, buf, sizeof buf);

  /* Every CUP must stay in bounds, and the block must use more than one row
     (the editor addresses the wrapped rows it draws). The last CUP is where
     the final redraw parked the caret. */
  int in_bounds = 1, min_row = 0, max_row = 0, seen = 0;
  long last_col = 0;
  for (char *q = buf; (q = strstr(q, "\033[")) != NULL; ) {
    q += 2;
    char *end;
    long row = strtol(q, &end, 10);
    if (*end != ';') continue;
    long col = strtol(end + 1, &end, 10);
    if (*end != 'H') continue;
    if (col < 1 || col > ws.ws_col) in_bounds = 0; /* 1-based CUP */
    last_col = col;
    /* the footer owns the last three rows; only the block rows count here */
    if (row > ws.ws_row - 3) continue;
    if (!seen) { min_row = max_row = row; seen = 1; }
    else { if (row < min_row) min_row = row; if (row > max_row) max_row = row; }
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
  return in_bounds && seen && (max_row - min_row) >= span &&
         (caret <= 0 || last_col == caret);
}

/* Paste a multi-line block (wrapped in the bracketed-paste markers the editor
   turns on) and check the whole block lands in the prompt and nothing is
   submitted until Enter. Before the fix the first raw '\n' ended the line and
   started a turn, so only "alpha" survived and "beta"/"gamma" became
   typeahead. Returns 1 if all three lines show in the block. */
static int paste_block(const char *stubdir) {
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
  buf[0] = 0;                                  /* watch only the paste */
  (void)!write(master, BP_BEGIN "alpha\nbeta\ngamma\n" BP_END,
               strlen(BP_BEGIN "alpha\nbeta\ngamma\n" BP_END));
  pump(master, 0.8, buf, sizeof buf);
  /* all three lines rendered inside the one block: beta/gamma could only be
     there if the paste was kept together rather than submitted at alpha's
     newline. A committed turn would show "beta" as a fresh "> beta" line
     (the pre-fix behaviour); the block rows use a "  " continuation prefix. */
  int ok = strstr(buf, "alpha") && strstr(buf, "beta") && strstr(buf, "gamma")
           && !strstr(buf, "> \033[0mbeta");

  buf[0] = 0;
  (void)!write(master, "\025", 1);             /* ^U: clear the block */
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

  /* A prompt wider than the terminal must wrap to more rows, all in bounds. */
  /* 100 ASCII columns over 37-column rows: at least three rows. */
  if (!long_line_wraps(stubdir, "a", 100, 2, 0)) {
    fprintf(stderr, "FAIL a long prompt must wrap within the width\n");
    fails++;
  }
  /* 30 x U+4E2D, two columns each: 18 fill a 37-column row (36), so 12 go
     to the second and the caret parks at 1-based column 2 + 24 + 1 = 27.
     Counting one column per glyph put all 30 on one 62-column row. */
  if (!long_line_wraps(stubdir, "\xe4\xb8\xad", 30, 1, 27)) {
    fprintf(stderr, "FAIL a wide-glyph prompt must wrap at two columns each\n");
    fails++;
  }
  /* A pasted multi-line block must land whole, with no early submit. */
  if (!paste_block(stubdir)) {
    fprintf(stderr, "FAIL a pasted block must not submit at the first newline\n");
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
