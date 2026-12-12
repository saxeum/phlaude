/* test.c -- unit tests for the parts that do not need a terminal, a socket or
   a fork. `make test` builds and runs this.
 *
 * What is covered: the growable string, dotenv lookup, the JSON reader and
 * writer, the column arithmetic the footer and the thinking block wrap on, the
 * shared escape-sequence machine, the bash tool's argument parser and its
 * log head/tail summary, and the tool schema the request advertises.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>

#include "../src/agent.h"
#include "../src/api.h"
#include "../src/backend.h"
#include "../src/bash.h"
#include "../src/caps.h"
#include "../src/context.h"
#include "../src/ctx.h"
#include "../src/git.h"
#include "../src/herdr.h"
#include "../src/json.h"
#include "../src/panes.h"
#include "../src/session.h"
#include "../src/sha256.h"
#include "../src/trace.h"
#include "../src/tty.h"
#include "../src/util.h"

static int fails;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
      fails++;                                                          \
    }                                                                   \
  } while (0)

#define CHECK_STR(got, want)                                            \
  do {                                                                  \
    const char *g_ = (got), *w_ = (want);                               \
    if (!g_ || strcmp(g_, w_)) {                                        \
      fprintf(stderr, "FAIL %s:%d  got \"%s\", want \"%s\"\n",          \
              __FILE__, __LINE__, g_ ? g_ : "(null)", w_);              \
      fails++;                                                          \
    }                                                                   \
  } while (0)

static void test_buf(void) {
  buf b = {0};
  buf_adds(&b, "hello");
  buf_addc(&b, ' ');
  buf_addf(&b, "%s %d", "world", 42);
  CHECK_STR(b.p, "hello world 42");

  /* buf_addf must not silently truncate: this used to stop at 512 bytes */
  buf big = {0};
  for (int i = 0; i < 200; i++) buf_addf(&big, "%d,", i % 10);
  CHECK(big.n == 400);
  CHECK(strstr(big.p, "9,0,1,2,") != NULL);

  buf_free(&b); /* buf_copy appends; that is checked below */
  buf_free(&big);

  buf x = {0}, y = {0};
  buf_adds(&y, "abc");
  buf_copy(&x, &y);
  CHECK_STR(x.p, "abc");
  buf_free(&x);
  buf_free(&y);
}

static void test_env_file(void) {
  const char *path = "/tmp/chat-test.env";
  FILE *f = fopen(path, "w");
  fprintf(f, "# comment\nA=1\nexport B=\"two words\"\nC='quoted'\nD=\nE=edge  \n");
  fclose(f);
  char *v;
  v = env_file_get(path, "A");
  CHECK_STR(v, "1");
  free(v);
  v = env_file_get(path, "B");
  CHECK_STR(v, "two words");
  free(v);
  v = env_file_get(path, "C");
  CHECK_STR(v, "quoted");
  free(v);
  v = env_file_get(path, "E");
  CHECK_STR(v, "edge");
  free(v);
  CHECK(env_file_get(path, "MISSING") == NULL);
  remove(path);
}

static void test_json_read(void) {
  const char *v;
  size_t n;

  /* a tool-call delta, the shape the SSE parser feeds on */
  const char *j = "{\"tool_calls\":[{\"index\":0,\"id\":\"a\",\"type\":\"function\","
                  "\"function\":{\"name\":\"bash\","
                  "\"arguments\":\"{\\\"command\\\": \\\"ls -la\\\"}\"}}]}";
  CHECK(jfield(j, "\"id\":", &v, &n) != NULL);
  CHECK(n == 1 && v[0] == 'a');

  const char *seg = jfield(j, "\"arguments\":", &v, &n);
  CHECK(seg != NULL);
  buf args = {0};
  jdec(&args, v, n);
  CHECK_STR(args.p, "{\"command\": \"ls -la\"}");
  CHECK(jfield(args.p, "\"command\":", &v, &n) != NULL);
  buf_free(&args);

  CHECK(jnum(j, "\"index\":", -1) == 0);
  CHECK(jnum(j, "\"missing\":", 7) == 7);
  CHECK(jdbl("{\"cost\":0.0001234}", "\"cost\":", 0) > 0.00012);
  CHECK(jfield("{\"content\":null}", "\"content\":", &v, &n) == NULL);
  CHECK(jkey("{\"usage\": {\"a\":1}}", "\"usage\":") != NULL);

  /* decoding: escapes, \u, and a surrogate pair (emoji) */
  buf d = {0};
  const char *esc = "a\\nb\\u00e9\\ud83d\\ude00\\\"\\\\";
  jdec(&d, esc, strlen(esc));
  CHECK_STR(d.p, "a\nb\xc3\xa9\xf0\x9f\x98\x80\"\\");
  buf_free(&d);
}

static void test_json_write(void) {
  buf b = {0};
  json_escape(&b, "a\"b\\c\nd\te", 9);
  CHECK_STR(b.p, "a\\\"b\\\\c\\nd\\te");
  buf_free(&b);
}

/* The SSE parser, driven without a socket. The serious bug was that a single
   delta carrying two tool calls kept only the first: the model issued two
   commands and one vanished. sse_feed() runs the real handle_line/handle_chunk
   path, so this catches a regression on the exact wire shape. */
static void test_sse_tool_calls(void) {
  Stream st;
  memset(&st, 0, sizeof st);

  /* one delta, two tool calls -- the review's reproduction */
  const char *sse =
      "data: {\"choices\":[{\"delta\":{\"tool_calls\":["
      "{\"index\":0,\"id\":\"a1\",\"type\":\"function\","
        "\"function\":{\"name\":\"bash\","
        "\"arguments\":\"{\\\"command\\\":\\\"echo ONE\\\"}\"}},"
      "{\"index\":1,\"id\":\"b2\",\"type\":\"function\","
        "\"function\":{\"name\":\"bash\","
        "\"arguments\":\"{\\\"command\\\":\\\"echo TWO\\\"}\"}}"
      "]}}]}\n"
      "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n"
      "data: [DONE]\n";
  sse_feed(&st, sse, strlen(sse));

  CHECK(st.done == 1);
  CHECK_STR(st.finish_reason, "tool_calls");
  CHECK(st.ntc == 2);
  if (st.ntc == 2) {
    CHECK_STR(st.tc[0].id, "a1");
    CHECK_STR(st.tc[0].name, "bash");
    CHECK(st.tc[0].args.n && strstr(st.tc[0].args.p, "echo ONE"));
    CHECK_STR(st.tc[1].id, "b2");
    CHECK_STR(st.tc[1].name, "bash");
    CHECK(st.tc[1].args.n && strstr(st.tc[1].args.p, "echo TWO"));
  }
  stream_free(&st);

  /* arguments streamed across deltas: the id/name arrive first, the argument
     fragments later, and the second delta repeats only the index */
  Stream st2;
  memset(&st2, 0, sizeof st2);
  const char *p1 = "data: {\"choices\":[{\"delta\":{\"tool_calls\":["
                   "{\"index\":0,\"id\":\"x\",\"function\":"
                   "{\"name\":\"bash\",\"arguments\":\"{\\\"comm\"}}]}}]}\n";
  const char *p2 = "data: {\"choices\":[{\"delta\":{\"tool_calls\":["
                   "{\"index\":0,\"function\":{\"arguments\":"
                   "\"and\\\":\\\"ls\\\"}\"}}]}}]}\n";
  sse_feed(&st2, p1, strlen(p1));
  sse_feed(&st2, p2, strlen(p2));
  CHECK(st2.ntc == 1);
  if (st2.ntc == 1) {
    CHECK_STR(st2.tc[0].id, "x");
    char *a = strndup(st2.tc[0].args.p, st2.tc[0].args.n);
    CHECK(a && strstr(a, "command"));
    CHECK(a && strstr(a, "ls"));
    free(a);
  }
  stream_free(&st2);

  /* a delta split across two reads must not lose or double a call */
  Stream st3;
  memset(&st3, 0, sizeof st3);
  const char *whole = "data: {\"choices\":[{\"delta\":{\"tool_calls\":["
                      "{\"index\":0,\"id\":\"z\",\"function\":"
                      "{\"name\":\"bash\",\"arguments\":\"{}\"}}]}}]}\n";
  size_t half = strlen(whole) / 2;
  sse_feed(&st3, whole, half);
  sse_feed(&st3, whole + half, strlen(whole) - half);
  CHECK(st3.ntc == 1);
  if (st3.ntc == 1) CHECK_STR(st3.tc[0].id, "z");
  stream_free(&st3);
}

static void test_columns(void) {
  CHECK(disp_cols("\xc2\xb7", 2) == 1);          /* U+00B7: 2 bytes, 1 column */
  CHECK(disp_cols("abc", 3) == 3);
  CHECK(disp_cols("\033[1;32mab\033[0m", 13) == 2); /* colour is free */
  /* main() set a UTF-8 locale, so wide glyphs count two */
  CHECK(disp_cols("\xe4\xb8\xad\xe6\x96\x87", 6) == 4); /* 中文 */
  CHECK(disp_cols("\xf0\x9f\x98\x80", 4) == 2);         /* U+1F600 */
  CHECK(disp_cols("e\xcc\x81", 3) == 1);  /* e + combining acute: no column */
  int w;
  CHECK(glyph_len("\xe4\xb8\xad" "a", 4, &w) == 3 && w == 2); /* whole glyph */
  CHECK(glyph_len("\xff" "a", 2, &w) == 1 && w == 1); /* a stray byte: 1 */
}

static void test_ansi(void) {
  int st = 0;
  const char *s = "\033]0;title\007ok\033[31mred\033[0m";
  buf out = {0};
  for (size_t i = 0; s[i]; i++)
    if (!ansi_skip(&st, (unsigned char)s[i])) buf_addc(&out, s[i]);
  CHECK_STR(out.p, "okred");
  buf_free(&out);
}

static void test_bash_args(void) {
  BashArgs a;
  CHECK(parse_bash_args("{\"command\":\"echo hi\",\"description\":\"d\"}", &a));
  CHECK_STR(a.command, "echo hi");
  CHECK_STR(a.description, "d");
  CHECK(a.async_ms == 120000);
  bash_args_free(&a);

  CHECK(parse_bash_args("{\"command\":\"x\",\"async_after_ms\":500}", &a));
  CHECK(a.async_ms == 500);
  bash_args_free(&a);

  /* no command: refuse rather than run an empty line. description was still
     allocated, so the caller must free it (this leaks under ASAN otherwise). */
  CHECK(!parse_bash_args("{\"description\":\"no command\"}", &a));
  CHECK(a.description != NULL);
  bash_args_free(&a);

  /* malformed JSON: nothing parsed, and nothing to free */
  BashArgs b = {0};
  CHECK(!parse_bash_args("not json at all", &b));
  bash_args_free(&b);
}

static void test_log_summary(void) {
  const char *path = "/tmp/chat-test.log";
  FILE *f = fopen(path, "w");
  for (int i = 1; i <= 2000; i++) fprintf(f, "line %d\n", i);
  fclose(f);

  int fd = open(path, O_RDONLY);
  buf out = {0};
  long lines = log_summary(fd, path, &out, 2000);
  close(fd);
  CHECK(lines == 2000);
  CHECK(strstr(out.p, "line 1\n") != NULL);
  CHECK(strstr(out.p, "line 400\n") != NULL);
  CHECK(strstr(out.p, "line 401\n") == NULL); /* head stops at 400 */
  CHECK(strstr(out.p, "1200 lines omitted") != NULL);
  CHECK(strstr(out.p, "line 2000\n") != NULL);
  CHECK(strstr(out.p, "line 1600\n") == NULL); /* tail starts at 1601 */
  CHECK(strstr(out.p, "line 1602\n") != NULL);
  buf_free(&out);

  /* short enough to be returned whole */
  f = fopen(path, "w");
  fprintf(f, "a\nb\nc\n");
  fclose(f);
  fd = open(path, O_RDONLY);
  buf small = {0};
  CHECK(log_summary(fd, path, &small, 3) == 3);
  CHECK_STR(small.p, "a\nb\nc\n");
  buf_free(&small);
  close(fd);

  /* a last line without a newline still counts */
  f = fopen(path, "w");
  fprintf(f, "x\ny\nz");
  fclose(f);
  fd = open(path, O_RDONLY);
  buf part = {0};
  CHECK(log_summary(fd, path, &part, 2) == 3);
  CHECK_STR(part.p, "x\ny\nz\n");
  buf_free(&part);
  close(fd);
  remove(path);
}

static void test_cap_result(void) {
  buf b = {0};
  buf_adds(&b, "start");
  for (size_t i = 0; i < 100 * 1024; i++) buf_addc(&b, 'x');
  buf_adds(&b, "end");
  size_t raw = b.n;
  cap_result(&b);
  /* MAX_RESULT is 16 KB: the kept result is near that, well under the input */
  CHECK(b.n < 20 * 1024);
  CHECK(b.n < raw);
  /* head and tail both survive; the summary marks the elided middle */
  CHECK(strncmp(b.p, "start", 5) == 0);
  CHECK(b.p[b.n - 3] == 'e' && b.p[b.n - 1] == 'd'); /* "end" */
  CHECK(strstr(b.p, "omitted from this result") != NULL);
  buf_free(&b);
}

/* The provider pin: shaped right, comma-split, empty means "emit nothing". */

/* ---------------------------------------------------------------- eviction */

/* Build a Msg with a role and some content; tcs==0 for none. */
static Msg mk(const char *role, const char *content, int ntc) {
  Msg m;
  memset(&m, 0, sizeof m);
  m.role = xstrdup(role);
  if (content) m.content = xstrdup(content);
  if (ntc) {
    m.tcs = calloc((size_t)ntc, sizeof *m.tcs);
    m.ntc = ntc;
  }
  return m;
}

static int has_role(Msg *msgs, int n, const char *role, const char *content) {
  for (int i = 0; i < n; i++)
    if (!strcmp(msgs[i].role, role) && msgs[i].content &&
        !strcmp(msgs[i].content, content))
      return 1;
  return 0;
}

static void free_all(Msg *msgs, int n) {
  for (int i = 0; i < n; i++) msg_free(&msgs[i]);
}

static void test_evict(void) {
  /* under budget: array untouched */
  {
    Msg m[2] = {mk("system", "sys", 0), mk("user", "hi", 0)};
    int n = evict_to_budget(m, 2, 10, 100, 100, CTX_MIN_KEEP);
    CHECK(n == 2);
    free_all(m, 2);
  }

  /* three turns, tiny budget: the oldest turn (and its tool result) is gone,
     the system prompt and the two newest turns survive. */
  {
    Msg *m = calloc(8, sizeof *m);
    int n = 0;
    m[n++] = mk("system", "sys", 0);
    m[n++] = mk("user", "u1", 0);
    m[n++] = mk("assistant", NULL, 1); /* tool_calls */
    m[n - 1].tcs[0].id = xstrdup("call_1");
    m[n - 1].tcs[0].name = xstrdup("bash");
    buf_adds(&m[n - 1].tcs[0].args, "{\"command\":\"ls\"}");
    m[n++] = mk("tool", "big output here", 0);
    m[n - 1].tool_call_id = xstrdup("call_1");
    m[n++] = mk("user", "u2", 0);
    m[n++] = mk("assistant", "a2", 0);
    m[n++] = mk("user", "u3", 0);
    m[n++] = mk("assistant", "a3", 0);
    CHECK(n == 8);

    int kept = evict_to_budget(m, n, 1000, 10, 10, CTX_MIN_KEEP);
    CHECK(kept == 5);
    CHECK_STR(m[0].role, "system"); /* pinned */
    CHECK(has_role(m, kept, "user", "u1") == 0);
    CHECK(has_role(m, kept, "tool", "big output here") == 0);
    CHECK(has_role(m, kept, "user", "u2") == 1);
    CHECK(has_role(m, kept, "user", "u3") == 1);
    CHECK(has_role(m, kept, "assistant", "a3") == 1);

    /* pairing holds: every tool result has a preceding tool_calls and vice
       versa in what remains. */
    for (int i = 0; i < kept; i++) {
      if (!strcmp(m[i].role, "tool"))
        CHECK(m[i].tool_call_id != NULL);
      if (!strcmp(m[i].role, "assistant"))
        for (int k = 0; k < m[i].ntc; k++) CHECK(m[i].tcs[k].id != NULL);
    }
    free_all(m, kept);
    free(m);
  }

  /* min_keep reserves the newest turns even when way over budget */
  {
    Msg *m = calloc(8, sizeof *m);
    int n = 0;
    m[n++] = mk("system", "sys", 0);
    m[n++] = mk("user", "u1", 0);
    m[n++] = mk("assistant", "a1", 0);
    m[n++] = mk("user", "u2", 0);
    m[n++] = mk("assistant", "a2", 0);
    m[n++] = mk("user", "u3", 0);
    m[n++] = mk("assistant", "a3", 0);
    CHECK(n == 7);
    int kept = evict_to_budget(m, n, 999999, 1, 1, 2);
    /* 3 turns, keep 2: exactly one turn dropped (u1+a1) */
    CHECK(kept == 5);
    CHECK(has_role(m, kept, "user", "u1") == 0);
    CHECK(has_role(m, kept, "user", "u2") == 1);
    CHECK(has_role(m, kept, "user", "u3") == 1);
    free_all(m, kept);
    free(m);
  }
}


static void test_ctx_budget(void) {
  /* explicit parse: valid, empty, junk, non-positive all handled */
  CHECK(ctx_parse_tokens("4096", 7) == 4096);
  CHECK(ctx_parse_tokens(NULL, 7) == 7);
  CHECK(ctx_parse_tokens("", 7) == 7);
  CHECK(ctx_parse_tokens("abc", 7) == 7);
  CHECK(ctx_parse_tokens("12x", 7) == 7);
  CHECK(ctx_parse_tokens("0", 7) == 7);
  CHECK(ctx_parse_tokens("-5", 7) == 7);

  /* env override feeds ctx_budget_tokens (first call caches) */
  setenv("CHAT_CTX_TOKENS", "8192", 1);
  CHECK(ctx_budget_tokens() == 8192);

  /* watermark: a percentage below the budget, clamped to [1, budget] */
  CHECK(ctx_watermark_tokens(1000, 70) == 700);
  CHECK(ctx_watermark_tokens(1000, 100) == 1000);
  CHECK(ctx_watermark_tokens(1000, 1) == 10);
  CHECK(ctx_watermark_tokens(1000, 0) == 10);   /* clamped up to 1% */
  CHECK(ctx_watermark_tokens(1000, 999) == 1000); /* clamped down to 100% */
  CHECK(ctx_watermark_tokens(0, 70) == 0);
  /* big values stay exact (no float rounding) */
  CHECK(ctx_watermark_tokens(128 * 1024, 70) == 128 * 1024 * 70 / 100);
}

/* Eviction now triggers at the budget but drains to the watermark: once over,
   it must drop turns until prompt_tokens <= low, not merely <= high. */
/* The what-if preview must not mutate the array and must agree with eviction
   about how many turns would go. */
static void test_ctx_preview(void) {
  Msg *m = calloc(12, sizeof *m);
  int n = 0;
  m[n++] = mk("system", "sys", 0);
  for (int i = 1; i <= 4; i++) {
    char u[8], a[8];
    snprintf(u, sizeof u, "u%d", i);
    snprintf(a, sizeof a, "a%d", i);
    m[n++] = mk("user", u, 0);
    m[n++] = mk("assistant", a, 32); /* 32 bytes each, so shares are clear */
  }
  CHECK(n == 9);

  CtxEvictPreview pv = ctx_preview_evict(m, n, 200, 100, 40, 1);
  CHECK(pv.turns > 0);
  CHECK(pv.total_bytes > 0);
  CHECK(pv.dropped_bytes > 0 && pv.dropped_bytes <= pv.total_bytes);
  /* nothing was moved: the newest turn is still at the head of its region */
  CHECK(has_role(m, n, "user", "u1") == 1);
  CHECK(has_role(m, n, "user", "u4") == 1);
  CHECK_STR(m[0].role, "system");

  /* under budget: nothing to drop */
  CtxEvictPreview none = ctx_preview_evict(m, n, 10, 100, 40, 1);
  CHECK(none.turns == 0 && none.dropped_bytes == 0);
  free_all(m, n);
  free(m);
}

/* trace_dir: an explicit dir wins, an explicit empty disables, and the
   default is $HOME/.chat/sessions. */
static void test_trace_dir(void) {
  setenv("CHAT_TRACE_DIR", "/tmp/chat-trace-x", 1);
  CHECK_STR(trace_dir(), "/tmp/chat-trace-x");
  setenv("CHAT_TRACE_DIR", "", 1);
  CHECK(trace_dir() == NULL);
  unsetenv("CHAT_TRACE_DIR");
  setenv("HOME", "/tmp/home-x", 1);
  CHECK_STR(trace_dir(), "/tmp/home-x/.chat/sessions");
  unsetenv("CHAT_TRACE_DIR"); /* leave the env as we found it for other tests */
}

static void test_trace_path(void) {
  buf b = {0};
  trace_path(&b, "/d", 123, 4567);
  CHECK_STR(b.p, "/d/123-4567.jsonl");
  buf_free(&b);
}

/* trace_rec is pure: build a record, render it, and check the line is the
   single JSON object a replay would parse back. */
static void test_trace_rec(void) {
  char path[] = "/tmp/chat-trace-recXXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0);
  FILE *f = fdopen(fd, "w+");
  CHECK(f != NULL);
  TraceRec r = {.kind = "request", .turn = 2, .iter = 1, .ptok = 1000,
                .cached = 800, .ctok = 42, .rtok = 7, .cost = 0.0012345,
                .ttft = 0.5, .tok_s = 12.5, .nmsgs = 5, .dropped = 1,
                .tools = 2};
  trace_rec(f, &r);
  rewind(f);
  char line[1024];
  CHECK(fgets(line, sizeof line, f) != NULL);
  /* one line, one object */
  CHECK(strchr(line, '\n') != NULL);
  CHECK(line[0] == '{' && strchr(line, '}') != NULL);
  CHECK(strstr(line, "\"kind\":\"request\"") != NULL);
  CHECK(strstr(line, "\"turn\":2") != NULL);
  CHECK(strstr(line, "\"ptok\":1000") != NULL);
  CHECK(strstr(line, "\"cached\":800") != NULL);
  CHECK(strstr(line, "\"cost\":0.00123450") != NULL);
  CHECK(strstr(line, "\"dropped\":1") != NULL);
  fclose(f);
  remove(path);
}

static void test_watermark_evict(void) {
  Msg *m = calloc(12, sizeof *m);
  int n = 0;
  m[n++] = mk("system", "sys", 0);
  for (int i = 1; i <= 5; i++) {
    char u[8], a[8];
    snprintf(u, sizeof u, "u%d", i);
    snprintf(a, sizeof a, "a%d", i);
    m[n++] = mk("user", u, 0);
    m[n++] = mk("assistant", a, 0);
  }
  CHECK(n == 11); /* system + 5 turns */
  /* over the ceiling (high=100), drain to low=40: 2 turns is ~ (11-1)/5 bytes
     each; the loop must keep going past the first drop until <= low. */
  int kept = evict_to_budget(m, n, 200, 100, 40, 1);
  CHECK(kept < n);
  /* oldest turns are gone, newest kept */
  CHECK_STR(m[0].role, "system");
  CHECK(has_role(m, kept, "user", "u5") == 1);
  CHECK(has_role(m, kept, "user", "u1") == 0);
  free_all(m, kept);
  free(m);
}

static void test_providers_json(void) {
  buf b = {0};
  providers_json(&b, "DeepInfra,Fireworks,Together");
  CHECK_STR(b.p,
            ",\"provider\":{\"order\":[\"DeepInfra\",\"Fireworks\",\"Together\"],"
            "\"allow_fallbacks\":true}");
  buf_free(&b);

  /* surrounding spaces and empty fields are tolerated, not emitted */
  buf c = {0};
  providers_json(&c, " Only ,,Second ");
  CHECK_STR(c.p,
            ",\"provider\":{\"order\":[\" Only \",\"Second \"],"
            "\"allow_fallbacks\":true}");
  buf_free(&c);

  /* no pin: nothing added, auto-routing stands */
  buf d = {0};
  providers_json(&d, "");
  CHECK(d.n == 0);
  providers_json(&d, NULL);
  CHECK(d.n == 0);
  buf_free(&d);
}

static void test_model_pick(void) {
  /* override wins when non-empty */
  CHECK_STR(model_pick("anthropic/claude-3.5", MODEL_ID),
            "anthropic/claude-3.5");
  /* empty or NULL falls back to the default */
  CHECK_STR(model_pick("", MODEL_ID), MODEL_ID);
  CHECK_STR(model_pick(NULL, MODEL_ID), MODEL_ID);
  /* the default itself is the documented deepseek id */
  CHECK_STR(model_pick(NULL, MODEL_NAME), MODEL_NAME);
}

static void test_tool_schema(void) {
  CHECK(strstr(bash_tool_desc(), "log") != NULL);
  buf p = {0};
  bash_tool_params(&p);
  CHECK(p.p && p.p[0] == '{');
  CHECK(strstr(p.p, "\"command\"") != NULL);
  CHECK(strstr(p.p, "\"description\"") != NULL);
  CHECK(strstr(p.p, "\"async_after_ms\"") != NULL);
  CHECK(strstr(p.p, "\"required\":[\"command\",\"description\"]") != NULL);
  /* braces balance: a schema that does not is a silent 400 */
  int depth = 0;
  for (const char *s = p.p; *s; s++) {
    if (*s == '{') depth++;
    else if (*s == '}') depth--;
    CHECK(depth >= 0);
  }
  CHECK(depth == 0);
  buf_free(&p);

  /* the catalog tracks the backend. Force each one: the tool list is fixed
     for the session, so the environment at build time must not decide this. */
  buf cat = {0};
  backend_force(BK_CLI);
  tools_json(&cat);
  CHECK(cat.p && cat.p[0] == '[');
  CHECK(strstr(cat.p, "\"name\":\"bash\"") != NULL);
  CHECK(strstr(cat.p, "\"name\":\"herdr\"") != NULL);
  int cd = 0, cb = 0;
  for (const char *s2 = cat.p; *s2; s2++) {
    if (*s2 == '{') cb++; else if (*s2 == '}') cb--;
    else if (*s2 == '[') cd++; else if (*s2 == ']') cd--;
    CHECK(cb >= 0 && cd >= 0);
  }
  CHECK(cb == 0 && cd == 0);
  buf_free(&cat);

  /* with no Herdr around, bash alone is advertised */
  buf only = {0};
  backend_force(BK_NONE);
  tools_json(&only);
  CHECK(strstr(only.p, "\"name\":\"bash\"") != NULL);
  CHECK(strstr(only.p, "\"name\":\"herdr\"") == NULL);
  buf_free(&only);
  backend_force(BK_NONE); /* leave a deterministic default for later tests */
}

/* jpretty: compact input indents, strings are never touched (so a brace or a
   comma inside the system prompt cannot break the walk). */
static void test_jpretty(void) {
    buf o = {0};
    jpretty(&o, "{\"a\":1,\"b\":[2,3]}", strlen("{\"a\":1,\"b\":[2,3]}"));
    CHECK_STR(o.p, "{\n  \"a\": 1,\n  \"b\": [\n    2,\n    3\n  ]\n}");
    buf_free(&o);

    /* a comma and a brace inside a string survive verbatim */
    buf s2 = {0};
    const char *in = "{\"role\":\"system\",\"content\":\"a,}b\"}";
    jpretty(&s2, in, strlen(in));
    CHECK(strstr(s2.p, "\"a,}b\"") != NULL);
    buf_free(&s2);
}

/* -v: the dump is valid JSON whose messages honor the cap, contains the system
   prompt first, and appends the tool catalog. Captured through a tmpfile, so
   no terminal or socket is involved. */
static void test_request_dump(void) {
    backend_force(BK_CLI);
    Msg *m = calloc(4, sizeof *m);
    int n = 0;
    m[n].role = xstrdup("system");
    m[n].content = xstrdup("SYS, with a } brace");
    n++;
    m[n].role = xstrdup("user");
    m[n].content = xstrdup("hello");
    n++;
    m[n].role = xstrdup("assistant");
    m[n].content = xstrdup("hi");
    n++;

    FILE *f = tmpfile();
    CHECK(f != NULL);
    request_dump(m, n, 2, f); /* system + one message */

    rewind(f);
    buf got = {0};
    char chunk[4096];
    size_t r;
    while ((r = fread(chunk, 1, sizeof chunk, f)) > 0) buf_add(&got, chunk, r);
    fclose(f);

    CHECK(got.p && got.p[0] == '{');
    CHECK(strstr(got.p, "\"role\": \"system\"") != NULL);
    CHECK(strstr(got.p, "\"SYS, with a } brace\"") != NULL);
    CHECK(strstr(got.p, "\"content\": \"hello\"") != NULL);
    /* the cap dropped the third message */
    CHECK(strstr(got.p, "\"content\": \"hi\"") == NULL);
    /* the tools array follows, and both tools are present */
    CHECK(strstr(got.p, "tools:") != NULL);
    CHECK(strstr(got.p, "\"name\": \"bash\"") != NULL);
    CHECK(strstr(got.p, "\"name\": \"herdr\"") != NULL);

    for (int i = 0; i < n; i++) {
        free(m[i].role);
        free(m[i].content);
    }
    free(m);
    buf_free(&got);
    backend_force(BK_NONE);
}

/* The brave helper, offline: BRAVE_FIXTURE makes it shape a saved response
   instead of calling the API, so the field extraction and markup stripping are
   pinned without a key or a socket. Runs from the repo root (make test). */
static void test_brave_helper(void) {
  FILE *f = popen("BRAVE_FIXTURE=tests/brave_fixture.json tools/brave query 2>&1",
                  "r");
  CHECK(f != NULL);
  if (!f) return;
  char out[4096];
  size_t n = fread(out, 1, sizeof out - 1, f);
  out[n] = 0;
  int rc = pclose(f);
  CHECK(rc == 0);
  CHECK(strstr(out, "First hit") != NULL);       /* title kept */
  CHECK(strstr(out, "<b>") == NULL);             /* markup stripped */
  CHECK(strstr(out, "https://example.com/one") != NULL);
  CHECK(strstr(out, "Snippet with markup") != NULL);
  CHECK(strstr(out, "Second hit") != NULL);
}


static void test_caps(void) {
  /* caps ask terminfo and fall back to VT100; both paths must produce a
     non-empty, parameterised sequence at 0-based coordinates. */
  caps_init();
  buf b = {0};
  cap_cup(&b, 0, 0);              /* row 1, col 1 */
  CHECK(b.n > 0);
  CHECK(memmem(b.p, b.n, "H", 1) != NULL); /* cup always ends in a cursor move */
  buf_free(&b);

  b = (buf){0};
  cap_csr(&b, 0, 5);
  if (caps_has_csr()) {
    /* a real csr renders a set-margins sequence; parameters must not leak
       as literal '%' or leave padding markers */
    CHECK(b.n > 0);
    CHECK(memmem(b.p, b.n, "%", 1) == NULL);
    CHECK(memmem(b.p, b.n, "$<", 2) == NULL);
  } else {
    CHECK(b.n == 0); /* absent capability: emit nothing, never guess */
  }
  buf_free(&b);
}

static void test_pane_id(void) {
  char id[64];
  /* the shape `herdr pane split`/`current` returns, with fields before it */
  const char *j = "{\"result\":{\"pane\":{\"agent_status\":\"unknown\","
                  "\"pane_id\":\"wQ:pF\",\"type\":\"pane_info\"}}}";
  CHECK(herdr_parse_pane_id(j, id, sizeof id) == 0);
  CHECK_STR(id, "wQ:pF");
  /* no id present: refuse rather than invent a pane */
  CHECK(herdr_parse_pane_id("{\"result\":{\"type\":\"ok\"}}", id, sizeof id) < 0);
  /* an id too long for the buffer is refused, not truncated */
  CHECK(herdr_parse_pane_id("{\"pane_id\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}",
                            id, 8) < 0);
}


static void test_git_parse(void) {
  /* clean, on a branch, in sync */
  GitInfo g;
  git_parse("# branch.oid 3d493ea\n# branch.head split-modules\n", &g);
  CHECK(g.valid == 1); /* headers alone: a clean repo on a branch */
  CHECK_STR(g.branch, "split-modules");
  CHECK_STR(g.oid, "3d493ea"); /* short HEAD, always recorded */
  CHECK(!g.detached && !g.ahead && !g.behind);

  /* a full dirty repo */
  const char *p =
      "# branch.oid abc1234def\n"
      "# branch.head main\n"
      "# branch.ab +2 -1\n"
      "1 .M N... 100644 100644 100644 aaa bbb file.c\n"
      "1 M. N... 100644 100644 100644 aaa bbb staged.c\n"
      "1 MM N... 100644 100644 100644 aaa bbb both.c\n"
      "? untracked.txt\n"
      "u UU N... 100644 100644 100644 100644 aaa bbb ccc conflict.c\n";
  git_parse(p, &g);
  CHECK(g.valid == 1);
  CHECK_STR(g.branch, "main");
  CHECK(g.ahead == 2 && g.behind == 1);
  CHECK_STR(g.oid, "abc1234");
  CHECK(g.staged == 2);    /* M. and MM */
  CHECK(g.modified == 2);  /* .M and MM */
  CHECK(g.untracked == 1);
  CHECK(g.conflicted == 1);

  /* detached head: branch.head is "(detached)", take the oid */
  git_parse("# branch.oid 0badc0ffee\n# branch.head (detached)\n",
            &g);
  CHECK(g.detached == 1);
  CHECK_STR(g.branch, "0badc0f");
  CHECK_STR(g.oid, "0badc0f");
  CHECK(g.valid == 1);

  /* unborn HEAD: no commit yet, so no short oid to show */
  git_parse("# branch.oid (initial)\n# branch.head main\n", &g);
  CHECK(g.valid == 1);
  CHECK_STR(g.branch, "main");
  CHECK(g.oid[0] == 0);

  /* moved-in-worktree-only (.T, no index change) and rename "2 R." line */
  git_parse("1 .T N... 100644 100644 100644 aaa bbb f\n"
            "2 R. N... 100644 100644 100644 aaa bbb R100 new\told\n",
            &g);
  CHECK(g.valid == 1);
  CHECK(g.staged == 1 && g.modified == 1);
}

static void test_git_render(void) {
  GitInfo g = {0};
  buf b = {0};
  git_render(&b, &g); /* invalid: nothing appended */
  CHECK(b.n == 0);

  g.valid = 1;
  snprintf(g.branch, sizeof g.branch, "main");
  snprintf(g.oid, sizeof g.oid, "abc1234");
  g.ahead = 2; g.behind = 1; g.staged = 3; g.modified = 1;
  g.untracked = 4; g.conflicted = 1;
  git_render(&b, &g);
  CHECK(strstr(b.p, "on ") && strstr(b.p, "main"));
  CHECK(strstr(b.p, "main abc1234")); /* branch then short oid */
  CHECK(strstr(b.p, "abc1234*"));     /* and the dirty star right after */
  CHECK(strstr(b.p, "\xe2\x86\x91""2"));
  CHECK(strstr(b.p, "\xe2\x86\x93""1"));
  CHECK(strstr(b.p, "+3") && strstr(b.p, "~1") &&
        strstr(b.p, "?4") && strstr(b.p, "!1"));

  /* a clean repo on a branch: oid shown, no star, no counts */
  buf_free(&b);
  b = (buf){0};
  g = (GitInfo){0};
  g.valid = 1;
  snprintf(g.branch, sizeof g.branch, "main");
  snprintf(g.oid, sizeof g.oid, "abc1234");
  git_render(&b, &g);
  CHECK(strstr(b.p, "main abc1234"));
  CHECK(!strchr(b.p, '*'));

  /* detached: the branch slot already holds the oid, so no duplicate, no star */
  buf_free(&b);
  b = (buf){0};
  g = (GitInfo){0};
  g.valid = 1;
  snprintf(g.branch, sizeof g.branch, "0badc0f");
  snprintf(g.oid, sizeof g.oid, "0badc0f");
  g.detached = 1;
  git_render(&b, &g);
  CHECK(strstr(b.p, "on 0badc0f"));
  CHECK(!strstr(b.p, "0badc0f 0badc0f"));
  buf_free(&b);
}

static void test_split_argv(void) {
  char **v = NULL;
  CHECK(split_argv("pane list", &v) == 2);
  CHECK_STR(v[0], "pane");
  CHECK_STR(v[1], "list");
  argv_free(v);

  /* double quotes keep a phrase together and are stripped */
  CHECK(split_argv("pane run w1:p2 \"npm test\"", &v) == 4);
  CHECK_STR(v[0], "pane");
  CHECK_STR(v[1], "run");
  CHECK_STR(v[2], "w1:p2");
  CHECK_STR(v[3], "npm test");
  argv_free(v);

  /* single quotes do the same */
  CHECK(split_argv("send-text 'a b'", &v) == 2);
  CHECK_STR(v[1], "a b");
  argv_free(v);

  /* backslash escapes the next char outside single quotes */
  CHECK(split_argv("a\\ b c", &v) == 2);
  CHECK_STR(v[0], "a b");
  CHECK_STR(v[1], "c");
  argv_free(v);

  CHECK(split_argv("   ", &v) == 0);
  argv_free(v);
}

/* The backend sniff: the CLI stamps HERDR_ENV/HERDR_PANE_ID, the desktop app
   stamps HC_TERMINAL_ID/HC_TERMINAL_SOCKET. Set/clear around each case; the
   process has no Herdr vars by default under `make test`. */
static void test_backend_env(void) {
  unsetenv("HERDR_ENV"); unsetenv("HERDR_PANE_ID");
  unsetenv("HC_TERMINAL_ID"); unsetenv("HC_TERMINAL_SOCKET");
  CHECK(backend_from_env() == BK_NONE);

  setenv("HERDR_ENV", "1", 1);
  CHECK(backend_from_env() == BK_CLI);
  unsetenv("HERDR_ENV");

  setenv("HERDR_PANE_ID", "w1:p2", 1); /* belt-and-braces CLI signal */
  CHECK(backend_from_env() == BK_CLI);
  unsetenv("HERDR_PANE_ID");

  setenv("HC_TERMINAL_ID", "t3j", 1);
  CHECK(backend_from_env() == BK_NATIVE);
  unsetenv("HC_TERMINAL_ID");

  setenv("HC_TERMINAL_SOCKET", "/run/user/1000/herdr-core/default.sock", 1);
  CHECK(backend_from_env() == BK_NATIVE);
  unsetenv("HC_TERMINAL_SOCKET");

  /* a "0" HERDR_ENV is not "inside" */
  setenv("HERDR_ENV", "0", 1);
  CHECK(backend_from_env() == BK_NONE);
  unsetenv("HERDR_ENV");

  /* force wins over the environment */
  backend_force(BK_CLI);
  setenv("HC_TERMINAL_ID", "t3j", 1);
  CHECK(backend() == BK_CLI); /* forced, not native */
  backend_force(BK_NONE);
  CHECK(backend() == BK_NONE);
  unsetenv("HC_TERMINAL_ID");
  backend_force(BK_NONE); /* keep the rest of the suite deterministic */
}

/* Program routing: the same `herdr` tool call becomes `herdr` (CLI),
   `herdr-app do ...` (an app command) or `hc ...` (a core command). */
static void test_herdr_program(void) {
  HerdrArgs a;

  /* app command -> herdr-app do <cmd> */
  CHECK(parse_herdr_args("{\"command\":\"space.new --name api\",\"description\":\"d\"}", &a));
  char **p = herdr_program_argv(BK_NATIVE, a.argv);
  CHECK_STR(p[0], "herdr-app");
  CHECK_STR(p[1], "do");
  CHECK_STR(p[2], "space.new");
  CHECK_STR(p[3], "--name");
  CHECK_STR(p[4], "api");
  CHECK(p[5] == NULL);
  argv_free(p);
  /* the original is left intact for the caller */
  CHECK_STR(a.argv[0], "herdr"); CHECK_STR(a.argv[1], "space.new");
  herdr_args_free(&a);

  /* core command -> hc <cmd> (no "do") */
  CHECK(parse_herdr_args("{\"command\":\"send t3j \\\"hi\\\"\",\"description\":\"d\"}", &a));
  p = herdr_program_argv(BK_NATIVE, a.argv);
  CHECK_STR(p[0], "hc");
  CHECK_STR(p[1], "send");
  CHECK_STR(p[2], "t3j");
  CHECK_STR(p[3], "hi");
  CHECK(p[4] == NULL);
  argv_free(p);
  herdr_args_free(&a);

  /* CLI backend is unchanged: herdr <cmd> */
  CHECK(parse_herdr_args("{\"command\":\"pane list\",\"description\":\"d\"}", &a));
  p = herdr_program_argv(BK_CLI, a.argv);
  CHECK_STR(p[0], "herdr");
  CHECK_STR(p[1], "pane");
  CHECK_STR(p[2], "list");
  CHECK(p[3] == NULL);
  argv_free(p);
  herdr_args_free(&a);
}

static void test_herdr_args(void) {
  HerdrArgs a;
  /* a plain subcommand keeps its shape, with "herdr" prepended */
  CHECK(parse_herdr_args("{\"command\":\"pane list\",\"description\":\"d\"}", &a));
  CHECK_STR(a.argv[0], "herdr");
  CHECK_STR(a.argv[1], "pane");
  CHECK_STR(a.argv[2], "list");
  CHECK(a.argv[3] == NULL);
  CHECK_STR(a.desc, "d");
  CHECK(a.async_ms == 120000);
  herdr_args_free(&a);

  /* a bare `pane <cmd>` is completed to `pane run <cmd>` */
  CHECK(parse_herdr_args("{\"command\":\"pane echo hi\",\"description\":\"d\"}", &a));
  CHECK_STR(a.argv[1], "pane");
  CHECK_STR(a.argv[2], "run");
  CHECK_STR(a.argv[3], "echo");
  CHECK_STR(a.argv[4], "hi");
  herdr_args_free(&a);

  /* a real pane verb is left alone (read is a verb) */
  CHECK(parse_herdr_args("{\"command\":\"pane read w1:p2\",\"description\":\"d\"}", &a));
  CHECK_STR(a.argv[2], "read");
  herdr_args_free(&a);

  /* agent prompt with quoted text survives as one argv slot */
  CHECK(parse_herdr_args(
      "{\"command\":\"agent prompt reviewer \\\"check\\\"\","
      "\"description\":\"d\"}", &a));
  CHECK_STR(a.argv[1], "agent");
  CHECK_STR(a.argv[2], "prompt");
  CHECK_STR(a.argv[3], "reviewer");
  CHECK_STR(a.argv[4], "check");
  herdr_args_free(&a);

  CHECK(parse_herdr_args("{\"command\":\"\",\"description\":\"d\"}", &a) == 0);
  herdr_args_free(&a);
  CHECK(parse_herdr_args("{\"description\":\"no cmd\"}", &a) == 0);
  herdr_args_free(&a);

  /* the schema says what the tool is for, per backend */
  CHECK(strstr(herdr_tool_desc_b(BK_CLI), "Herdr") != NULL);
  CHECK(strstr(herdr_tool_desc_b(BK_CLI), "pane") != NULL);
  CHECK(strstr(herdr_tool_desc_b(BK_NATIVE), "desktop app") != NULL);
  buf p = {0};
  herdr_tool_params_b(&p, BK_CLI);
  CHECK(p.p && strstr(p.p, "\"command\"") != NULL);
  CHECK(strstr(p.p, "\"required\":[\"command\",\"description\"]") != NULL);
  buf_free(&p);
}


static void test_sha256(void) {
  char o[65];
  sha256_hex("", 0, o);
  CHECK_STR(o, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  sha256_hex("abc", 3, o);
  CHECK_STR(o, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  /* a body long enough to need the second padding block */
  const char *s = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  sha256_hex(s, strlen(s), o);
  CHECK_STR(o, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  /* exactly 56 bytes: the length lands after a second block */
  sha256_hex("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 56, o);
  CHECK(strlen(o) == 64);
}

static void test_agent_b64(void) {
  buf b = {0};
  agent_b64(&b, "", 0);            CHECK_STR(b.p ? b.p : "", "");
  b.n = 0; if (b.p) b.p[0] = 0;
  agent_b64(&b, "f", 1);           CHECK_STR(b.p, "Zg==");
  b.n = 0; if (b.p) b.p[0] = 0;
  agent_b64(&b, "fo", 2);          CHECK_STR(b.p, "Zm8=");
  b.n = 0; if (b.p) b.p[0] = 0;
  agent_b64(&b, "foo", 3);         CHECK_STR(b.p, "Zm9v");
  b.n = 0; if (b.p) b.p[0] = 0;
  agent_b64(&b, "foobar", 6);      CHECK_STR(b.p, "Zm9vYmFy");
  buf_free(&b);
}

static void test_agent_osc_status(void) {
  buf o = {0};
  agent_osc_status(&o, "working", NULL, NULL);
  CHECK_STR(o.p, "\033]7501;state=working:app=phlaude\033\\");
  o.n = 0; if (o.p) o.p[0] = 0;
  /* a blocked report carries kind and a base64 message; control chars (a
     newline here) become spaces, per the protocol */
  agent_osc_status(&o, "blocked", "permission", "approve?\nyes");
  CHECK(strncmp(o.p, "\033]7501;state=blocked:app=phlaude:kind=permission:msg=", 49) == 0);
  /* base64("approve? yes") */
  CHECK(strstr(o.p, "YXBwcm92ZT8geWVz") != NULL);
  o.n = 0; if (o.p) o.p[0] = 0;
  agent_osc_status(&o, "clear", NULL, NULL);
  CHECK_STR(o.p, "\033]7501;state=clear:app=phlaude\033\\");
  buf_free(&o);
}

static void test_agent_osc_resume(void) {
  buf o = {0};
  /* no token: the report is refused, nothing is written */
  CHECK(agent_osc_resume(&o, "/usr/bin/chat", "abc", NULL, 1, 2) == -1);
  CHECK(agent_osc_resume(&o, "/usr/bin/chat", "abc", "", 1, 2) == -1);
  CHECK(agent_osc_resume(&o, "", "abc", "tok", 1, 2) == -1);
  /* a built report ends with a 64-hex mac and carries the three argv fields */
  o.n = 0; if (o.p) o.p[0] = 0;
  int rc = agent_osc_resume(&o, "chat", "abcdef", "token123", 42, 1000);
  CHECK(rc == 0);
  CHECK(strncmp(o.p, "\033]7577;pid=42:time=1000:argv=", 29) == 0);
  CHECK(strstr(o.p, "\033\\") != NULL);
  CHECK(strstr(o.p, ":mac=") != NULL);
  /* base64("chat"), base64("--resume"), base64("abcdef") */
  CHECK(strstr(o.p, "Y2hhdA==,LS1yZXN1bWU=,YWJjZGVm") != NULL);
  buf_free(&o);
}

static void test_session(void) {
  /* path naming is pure */
  char path[256];
  session_path(path, sizeof path, "/tmp/sess", "deadbeef");
  CHECK_STR(path, "/tmp/sess/deadbeef.json");

  /* a supplied id is reused verbatim; a bad one is ignored (minted instead) */
  setenv("CHAT_TRACE_DIR", "/tmp/chat-sess-test", 1);
  session_open("0123456789abcdef0123456789abcdef");
  CHECK_STR(session_id(), "0123456789abcdef0123456789abcdef");
  CHECK(session_restored() == 1);
  session_path(path, sizeof path, session_dir(), session_id());
  FILE *f = fopen(path, "r");
  CHECK(f != NULL);
  if (f) {
    char line[512];
    CHECK(fgets(line, sizeof line, f) != NULL);
    CHECK(strstr(line, "\"id\":\"0123456789abcdef0123456789abcdef\"") != NULL);
    fclose(f);
  }
  remove(path);

  /* a malformed id is refused: a fresh 32-hex id is minted */
  session_open("not-a-uuid");
  CHECK(strlen(session_id()) == 32);
  CHECK(session_restored() == 0);
  session_path(path, sizeof path, session_dir(), session_id());
  remove(path);
  unsetenv("CHAT_TRACE_DIR");
}


static void test_context_find(void) {
  char dir[] = "/tmp/chat-ctx-XXXXXX";
  CHECK(mkdtemp(dir) != NULL);

  CHECK(context_find_file(dir) == NULL); /* nothing there yet */

  char plain[PATH_MAX], over[PATH_MAX];
  snprintf(plain, sizeof plain, "%s/AGENTS.md", dir);
  snprintf(over, sizeof over, "%s/AGENTS.override.md", dir);
  FILE *f = fopen(plain, "w");
  fprintf(f, "plain rules\n");
  fclose(f);
  char *v = context_find_file(dir);
  CHECK_STR(v, plain); /* plain wins when no override */
  free(v);

  f = fopen(over, "w");
  fprintf(f, "override rules\n");
  fclose(f);
  v = context_find_file(dir);
  CHECK_STR(v, over); /* override wins over plain */
  free(v);

  remove(plain);
  remove(over);
  rmdir(dir);
}

static void test_context_append(void) {
  char root[] = "/tmp/chat-ctx-XXXXXX";
  CHECK(mkdtemp(root) != NULL);
  char sub[PATH_MAX], rfile[PATH_MAX], sfile[PATH_MAX], home[PATH_MAX],
      gfile[PATH_MAX], gdir[PATH_MAX];
  snprintf(sub, sizeof sub, "%s/pkg", root);
  snprintf(rfile, sizeof rfile, "%s/AGENTS.md", root);
  snprintf(sfile, sizeof sfile, "%s/AGENTS.md", sub);
  char hcfg[PATH_MAX];
  snprintf(home, sizeof home, "%s/home", root);
  snprintf(hcfg, sizeof hcfg, "%s/.config", home);
  snprintf(gdir, sizeof gdir, "%s/.config/phlaude", home);
  snprintf(gfile, sizeof gfile, "%s/AGENTS.md", gdir);
  CHECK(mkdir(sub, 0700) == 0);
  CHECK(mkdir(home, 0700) == 0);
  CHECK(mkdir(hcfg, 0700) == 0);
  CHECK(mkdir(gdir, 0700) == 0);

  FILE *f = fopen(rfile, "w");
  fprintf(f, "ROOT-RULE\n");
  fclose(f);
  f = fopen(sfile, "w");
  fprintf(f, "SUBDIR-RULE\n");
  fclose(f);
  f = fopen(gfile, "w");
  fprintf(f, "GLOBAL-RULE\n");
  fclose(f);

  unsetenv("CHAT_NO_AGENTS");
  buf b = {0};
  int n = context_append(&b, sub, home);
  CHECK(n == 3); /* global + repo root + subdir */
  CHECK(b.p != NULL);
  const char *g = strstr(b.p, "GLOBAL-RULE");
  const char *r = strstr(b.p, "ROOT-RULE");
  const char *s = strstr(b.p, "SUBDIR-RULE");
  CHECK(g && r && s && g < r && r < s); /* global first, specific last */
  CHECK(strstr(b.p, "Project instructions"));
  buf_free(&b);

  setenv("CHAT_NO_AGENTS", "1", 1);
  buf c = {0};
  CHECK(context_append(&c, sub, home) == 0);
  CHECK(c.p == NULL);
  buf_free(&c);
  unsetenv("CHAT_NO_AGENTS");

  setenv("CHAT_AGENTS_MAX", "4", 1);
  buf d = {0};
  context_append(&d, sub, home);
  CHECK(d.n <= 4 + 128); /* headers, but content bytes are capped */
  buf_free(&d);
  unsetenv("CHAT_AGENTS_MAX");

  remove(rfile); remove(sfile); remove(gfile);
  rmdir(gdir); rmdir(hcfg); rmdir(home); rmdir(sub); rmdir(root);
}

int main(void) {
  setlocale(LC_CTYPE, "C.UTF-8"); /* as chat's main() does; utf8_locale caches */
  test_buf();
  test_sha256();
  test_agent_b64();
  test_agent_osc_status();
  test_agent_osc_resume();
  test_session();
  test_env_file();
  test_context_find();
  test_context_append();
  test_json_read();
  test_json_write();
  test_sse_tool_calls();
  test_columns();
  test_ansi();
  test_bash_args();
  test_split_argv();
  test_backend_env();
  test_herdr_program();
  test_herdr_args();
  test_log_summary();
  test_cap_result();
  test_evict();
  test_ctx_budget();
  test_ctx_preview();
  test_watermark_evict();
  test_trace_dir();
  test_trace_path();
  test_trace_rec();
  test_tool_schema();
  test_providers_json();
  test_model_pick();
  test_caps();
  test_pane_id();
  test_git_parse();
  test_git_render();
  test_brave_helper();

  if (fails) {
    printf("%d check(s) failed\n", fails);
    return 1;
  }
  printf("all checks passed\n");
  return 0;
}
