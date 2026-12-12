/* bash.c -- the one tool: run a command, log it, hand back its head and tail. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bash.h"
#include "json.h"
#include "panes.h"
#include "tty.h"
#include "ui.h"

/* Upper bound on what one command may put into the conversation. */
#define MAX_PART (200 * 1024)  /* bytes per head/tail segment */
#define MAX_RESULT (16 * 1024) /* bytes of tool output kept in one message;
                                  the log file holds the rest */
#define HEAD_LINES 400
#define TAIL_LINES 400
#define ASYNC_DEFAULT_MS 120000L

int parse_bash_args(const char *json, BashArgs *a) {
  const char *v;
  size_t n;
  memset(a, 0, sizeof *a);
  a->async_ms = ASYNC_DEFAULT_MS;
  if (jfield(json, "\"command\":", &v, &n)) {
    buf b = {0};
    jdec(&b, v, n);
    a->command = b.p ? b.p : xstrdup("");
  }
  if (jfield(json, "\"description\":", &v, &n)) {
    buf b = {0};
    jdec(&b, v, n);
    a->description = b.p ? b.p : xstrdup("");
  }
  const char *p = jkey(json, "\"async_after_ms\":");
  if (p) a->async_ms = strtol(p, NULL, 10);
  return a->command != NULL;
}

/* Directory for command logs, created once. */
const char *log_dir(void) {
  static char path[4096];
  if (!path[0]) {
    const char *t = getenv("TMPDIR");
    snprintf(path, sizeof path, "%s/chat-bash", (t && *t) ? t : "/tmp");
    if (mkdir(path, 0700) && errno != EEXIST)
      snprintf(path, sizeof path, "%s", (t && *t) ? t : "/tmp");
  }
  return path;
}

/* Commands left running past their deadline. Their status is collected
   rather than discarded, so a background job that exits is reported. */
typedef struct {
  pid_t pid;
  char *log;
} BgJob;

static BgJob g_bg[64];
static int g_nbg;

static void remember_background(pid_t pid, const char *log) {
  if (g_nbg == (int)(sizeof g_bg / sizeof g_bg[0])) {
    /* full: drop the oldest, which stays findable through its log path */
    free(g_bg[0].log);
    memmove(g_bg, g_bg + 1, sizeof(BgJob) * (size_t)(g_nbg - 1));
    g_nbg--;
  }
  g_bg[g_nbg].pid = pid;
  g_bg[g_nbg].log = xstrdup(log);
  g_nbg++;
}

/* Collect any finished background job; report it on stderr. */
void reap_background(void) {
  for (int i = 0; i < g_nbg; i++) {
    int status = 0;
    pid_t r = waitpid(g_bg[i].pid, &status, WNOHANG);
    if (r == 0) continue; /* still running */
    if (r == g_bg[i].pid) {
      int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
      ewf(C_DIM, "[background %d finished, exit %d | log %s]\n", (int)g_bg[i].pid,
          code, g_bg[i].log);
    }
    free(g_bg[i].log);
    memmove(g_bg + i, g_bg + i + 1, sizeof(BgJob) * (size_t)(g_nbg - i - 1));
    g_nbg--;
    i--;
  }
}

/* Cap one tool result: head and tail kept, middle elided. */
void cap_result(buf *out) {
  if (out->n <= MAX_RESULT) return;
  buf t = {0};
  size_t head = MAX_RESULT / 2, tail = MAX_RESULT / 2;
  buf_add(&t, out->p, head);
  buf_addf(&t, "\n[%zu bytes omitted from this result; read the log file]\n",
           out->n - head - tail);
  buf_add(&t, out->p + out->n - tail, tail);
  buf_free(out);
  *out = t;
}

/* Copy [from,to) of a log into out. Returns 1 if the part was cut short. */
static int emit_range(int fd, off_t from, off_t to, buf *out) {
  if (to <= from) return 0;
  if (lseek(fd, from, SEEK_SET) < 0) return 0;
  char b[65536];
  size_t written = 0;
  off_t left = to - from;
  while (left > 0) {
    size_t want = left < (off_t)sizeof b ? (size_t)left : sizeof b;
    ssize_t r = read(fd, b, want);
    if (r <= 0) break;
    size_t keep = (size_t)r;
    if (written + keep > MAX_PART) {
      keep = MAX_PART - written;
      buf_add(out, b, keep);
      return 1;
    }
    buf_add(out, b, keep);
    written += keep;
    left -= r;
  }
  return 0;
}

/* Offset just past the HEAD_LINES-th newline: one short forward read. */
static off_t head_end_of(int fd, off_t size) {
  if (lseek(fd, 0, SEEK_SET) < 0) return size;
  char b[65536];
  long seen = 0;
  off_t pos = 0;
  ssize_t r;
  while ((r = read(fd, b, sizeof b)) > 0) {
    for (ssize_t i = 0; i < r; i++) {
      if (b[i] != '\n') continue;
      if (++seen == HEAD_LINES) return pos + i + 1;
    }
    pos += r;
  }
  return size;
}

/* Offset where the last TAIL_LINES lines begin: read backwards from EOF. */
static off_t tail_start_of(int fd, off_t size) {
  char b[32768];
  long seen = 0;
  off_t end = size;
  while (end > 0) {
    off_t from = end > (off_t)sizeof b ? end - sizeof b : 0;
    size_t want = (size_t)(end - from);
    if (pread(fd, b, want, from) != (ssize_t)want) return 0;
    for (size_t i = want; i-- > 0;) {
      if (b[i] != '\n') continue;
      if (++seen > TAIL_LINES) return from + (off_t)i + 1;
    }
    end = from;
  }
  return 0;
}

/* First HEAD_LINES and last TAIL_LINES lines of the log, in out. total is the
   line count taken while the output was drained, so this never re-reads the
   whole file. Returns the line count. */
long log_summary(int fd, const char *path, buf *out, long nl) {
  struct stat sb;
  if (fstat(fd, &sb) != 0) return 0;
  off_t size = sb.st_size;
  if (size <= 0) return 0;

  long total = nl;
  char last;
  if (pread(fd, &last, 1, size - 1) == 1 && last != '\n') total++; /* partial last line */
  if (total <= 0) return 0;

  if (total <= HEAD_LINES + TAIL_LINES) {
    if (emit_range(fd, 0, size, out)) buf_adds(out, "\n[truncated; read the log file]\n");
    if (out->n && out->p[out->n - 1] != '\n') buf_addc(out, '\n');
    return total;
  }

  off_t head_end = head_end_of(fd, size);
  off_t tail_start = tail_start_of(fd, size);
  if (emit_range(fd, 0, head_end, out)) buf_adds(out, "[truncated]\n");
  if (out->n && out->p[out->n - 1] != '\n') buf_addc(out, '\n');
  buf_addf(out, "[... %ld lines omitted; full log: %s]\n",
           total - HEAD_LINES - TAIL_LINES, path);
  if (emit_range(fd, tail_start, size, out)) buf_adds(out, "[truncated]\n");
  if (out->n && out->p[out->n - 1] != '\n') buf_addc(out, '\n');
  return total;
}

/* Live echo of command output, with terminal escapes dropped: a file that
   prints one should not be able to retitle the terminal or write to the
   clipboard (OSC 52). The log keeps the raw bytes for the model. */
static void echo_filtered(int *state, const char *s, size_t n) {
  buf o = {0};
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (ansi_skip(state, c)) continue;
    if (c == '\n' || c == '\t' || c == '\r' || (c >= 0x20 && c != 0x7f))
      buf_addc(&o, (char)c);
  }
  if (o.n) {
    if (panes_active()) panes_tool(o.p, o.n);
    else (void)!write(1, o.p, o.n);
  }
  buf_free(&o);
}

/* Copy new log bytes to stdout, counting newlines on the way. */
static void drain_to(int fd, char *b, size_t bn, long *nl, int *ef) {
  if (fd < 0) return;
  ssize_t r;
  while ((r = read(fd, b, bn)) > 0) {
    for (ssize_t i = 0; i < r; i++)
      if (b[i] == '\n') (*nl)++;
    echo_filtered(ef, b, (size_t)r);
  }
}

/* Run a program to completion; echo its output live, collect head/tail into
   out. How argv is interpreted (a bash string vs. an argv vector) is chosen
   by the spawn helper below, so bash and the herdr tool share this whole
   poll/interrupt/async/log loop. */
int run_program(char *const argv[], int argv_is_bash, long async_ms,
                const char *logpath, buf *out) {
  int logfd = open(logpath, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC | O_LARGEFILE,
                   0600);
  if (logfd < 0) {
    buf_addf(out, "[chat: cannot create log %s: %s]\n", logpath, strerror(errno));
    return 0;
  }
  reap_background();

  double t0 = now_s();
  pid_t pid = fork();
  if (pid == 0) {
    setpgid(0, 0); /* own process group: outlives chat, survives ^C */
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) { dup2(devnull, 0); close(devnull); }
    dup2(logfd, 1);
    dup2(logfd, 2);
    close(logfd);
    if (argv_is_bash) execl("/bin/bash", "bash", "-c", argv[0], (char *)NULL);
    else execvp(argv[0], argv);
    _exit(127);
  }
  close(logfd);
  if (pid < 0) {
    buf_addf(out, "[chat: fork failed: %s]\n", strerror(errno));
    return 0;
  }
  setpgid(pid, pid); /* also here: ESC can arrive before the child runs */

  int fd = open(logpath, O_RDONLY | O_CLOEXEC | O_LARGEFILE);
  char b[65536];
  int ef = 0;
  int status = 0, alive = 1, interrupted = 0, stopped = 0;
  long nl = 0;
  double deadline = async_ms > 0 ? t0 + (double)async_ms / 1000.0 : 0.0;

  for (;;) {
    drain_to(fd, b, sizeof b, &nl, &ef);
    int esc = 0;
    if (key_poll(0, &esc) && esc) g_cancel = 1;
    if (g_cancel) {
      interrupted = 1;
      break;
    }
    /* WUNTRACED so a SIGTTIN/SIGTSTP stop (state T) is reported as a stop
       rather than looking like the unchanged child a plain WNOHANG returns. */
    pid_t w = waitpid(pid, &status, WNOHANG | WUNTRACED);
    if (w == pid) {
      drain_to(fd, b, sizeof b, &nl, &ef);
      stopped = WIFSTOPPED(status);
      alive = 0;
      break;
    }
    if (w == -1 && errno == ECHILD) { /* reaped elsewhere: treat as done */
      alive = 0;
      break;
    }
    if (deadline > 0) {
      double left = deadline - now_s();
      if (left <= 0) break;
      /* The window between the wait and the sleep is where a mid-range
         async_after_ms used to overrun: it always slept its nap even when
         less than a nap was left, and a SIGINT (EINTR) counted the whole
         sleep as elapsed. Sleep the smaller of the nap and what is left, and
         only on a full sleep. */
      long nap_ms = (now_s() - t0) < 0.25 ? 4 : 20;
      double want = nap_ms < left * 1000.0 ? nap_ms : left * 1000.0;
      struct timespec ts = {0, (long)(want * 1e6)};
      status_tick(); /* animate the busy light while the command runs */
      if (nanosleep(&ts, NULL) < 0 && errno == EINTR) continue;
    } else {
      long nap_ms = (now_s() - t0) < 0.25 ? 4 : 20;
      struct timespec ts = {0, nap_ms * 1000 * 1000};
      status_tick(); /* animate the busy light while the command runs */
      nanosleep(&ts, NULL);
    }
  }

  long ms = (long)((now_s() - t0) * 1000.0);
  if (interrupted) {
    if (kill(-pid, SIGTERM) != 0) kill(pid, SIGTERM);
    kill(pid, SIGCONT); /* the group may be stopped; a pending TERM needs it */
    int done = 0;
    for (int i = 0; i < 100 && !done; i++) {
      if (waitpid(pid, &status, WNOHANG) == pid) done = 1;
      else {
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
      }
    }
    if (!done) {
      if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    drain_to(fd, b, sizeof b, &nl, &ef);
    buf_addf(out, "[interrupted by user after %ldms: killed process group %d]\n",
             ms, (int)pid);
    if (fd >= 0) log_summary(fd, logpath, out, nl);
    buf_addf(out, "[log: %s]\n", logpath);
    ewf(C_ERR, "[interrupted: killed %d after %ldms]\n", (int)pid, ms);
    if (fd >= 0) close(fd);
    fflush(stdout);
    fflush(stderr);
    return 1;
  }
  if (stopped) {
    /* A command that reads the terminal it inherited gets SIGTTIN-stopped
       (state T). WNOHANG reports it as unchanged, so a naive poll would spin
       on it forever and ESC, swallowed by the pane view, could not end it.
       Kill it and hand the model a clear line. */
    if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
    kill(pid, SIGCONT);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    alive = 0;
    drain_to(fd, b, sizeof b, &nl, &ef);
    if (fd >= 0) log_summary(fd, logpath, out, nl);
    if (!out->n) buf_adds(out, "(no output)\n");
    buf_addf(out, "[stopped: pid %d was waiting on the terminal; killed "
                  "after %ldms, log %s]\n", (int)pid, ms, logpath);
    ewf(C_ERR, "[stopped: killed %d (waiting on the terminal) after %ldms]\n",
        (int)pid, ms);
    if (fd >= 0) close(fd);
    fflush(stdout);
    fflush(stderr);
    return 0;
  }
  if (alive) {
    buf_addf(out, "[still running after %ldms: pid %d, log %s]\n", ms, (int)pid,
             logpath);
    buf_addf(out, "[inspect: tail -n 100 %s | stop: kill %d]\n", logpath, (int)pid);
    if (fd >= 0) log_summary(fd, logpath, out, nl);
    remember_background(pid, logpath);
    ewf(C_DIM, "[still running: pid %d | log %s]\n", (int)pid, logpath);
  } else {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    long lines = fd >= 0 ? log_summary(fd, logpath, out, nl) : 0;
    if (!out->n) buf_adds(out, "(no output)\n");
    buf_addf(out, "[exit %d in %ldms, %ld lines, log %s]\n", code, ms, lines,
             logpath);
    ewf(C_DIM, "[exit %d in %ldms | %ld lines | %s]\n", code, ms, lines, logpath);
  }
  if (fd >= 0) close(fd);
  fflush(stdout);
  fflush(stderr);
  return 0;
}

/* The bash tool: one command string, run by /bin/bash -c. */
int run_bash(const char *cmd, long async_ms, const char *logpath, buf *out) {
  char *argv[2] = {(char *)cmd, NULL};
  return run_program(argv, 1, async_ms, logpath, out);
}

const char *bash_tool_desc(void) {
  return "Run a command in the current workspace. Each call is a clean "
         "subshell starting in the working directory. stdout and stderr are "
         "captured in order in a log file; the result contains the first and "
         "last 400 lines plus the log path. A command still running after "
         "async_after_ms moves to the background and keeps running: the call "
         "returns its pid and log path. Inspect the log with tail, stop it "
         "with kill. There are no permission checks: the command runs "
         "immediately as the current user.";
}

void bash_tool_params(buf *out) {
  buf_adds(out, "{\"type\":\"object\",\"properties\":{");
  buf_adds(out, "\"command\":{\"type\":\"string\",\"description\":");
  buf_adds(out, "\"The command to run.\"},");
  buf_adds(out, "\"description\":{\"type\":\"string\",\"description\":");
  buf_adds(out, "\"Short summary of what the command does.\"},");
  buf_adds(out, "\"async_after_ms\":{\"type\":\"integer\",\"description\":");
  buf_adds(out, "\"Move the command to the background if it is still running ");
  buf_adds(out, "after this many milliseconds (default 120000).\"}},");
  buf_adds(out, "\"required\":[\"command\",\"description\"],");
  buf_adds(out, "\"additionalProperties\":false}");
}

void bash_args_free(BashArgs *a) {
  free(a->command);
  free(a->description);
  a->command = a->description = NULL;
}
