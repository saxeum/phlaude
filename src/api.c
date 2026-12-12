/* api.c -- the conversation's wire types and the OpenRouter chat stream. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <curl/curl.h>

#include "api.h"
#include "backend.h"
#include "bash.h"
#include "herdr.h"
#include "panes.h"
#include "json.h"
#include "tty.h"
#include "ui.h"

static CURL *g_curl;
static CURLM *g_multi;
static buf g_body;
static int g_quiet;

/* Thinking is displayed at a two-column hanging indent, wrapped to the
   terminal ourselves: the terminal's own wrap would put continuation lines
   back at column 0 and the block would lose its edge. */
static void think_indent(Stream *st) {
  if (!st->tindent) return;
  fputs("  ", stderr);
  st->tcol = 2;
  st->tindent = 0;
}

static void think_word(Stream *st, int width) {
  if (!st->tword.n) return;
  int room = width - 2;
  if (room < 20) room = 20;
  if (st->tcol > 2 && st->tcol + (int)st->tword.n > room) {
    fputc('\n', stderr);
    st->tindent = 1;
    st->tcol = 0;
  }
  think_indent(st);
  fwrite(st->tword.p, 1, st->tword.n, stderr);
  st->tcol += (int)st->tword.n;
  st->tword.n = 0;
}

static void think_put(Stream *st, const char *s, size_t n) {
  int width = term_width();
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (c == '\n') {
      think_word(st, width);
      fputc('\n', stderr);
      st->tindent = 1; /* indent written when the line has something on it */
      st->tcol = 0;
    } else if (c == ' ' || c == '\t') {
      think_word(st, width);
      if (!st->tindent && st->tcol < width - 1) {
        fputc(' ', stderr);
        st->tcol++;
      }
    } else {
      if (st->tword.n > 4096) think_word(st, width); /* unbroken token */
      buf_addc(&st->tword, c);
    }
  }
}

/* End the thinking block: finish the line and put the terminal's colour back,
   so grey italic cannot leak into the answer or the tool's own output. */
void thinking_close(Stream *st) {
  if (panes_active()) return; /* nothing was drawn inline to close */
  if (!st->thinking_open) return;
  think_word(st, term_width());
  fputc('\n', stderr);
  fputs(C_RST, stderr);
  fflush(stderr);
  st->thinking_open = 0;
  st->need_nl = 0;
}

static void show_reasoning(Stream *st, const char *v, size_t n) {
  if (g_quiet) return;
  /* With the pane view, the reasoning belongs in its own pane: decode into the
     same buffer the transcript would use, then hand the new bytes to the pane
     and print nothing here. */
  if (panes_active()) {
    size_t prev = st->reasoning.n;
    jdec(&st->reasoning, v, n);
    panes_think(st->reasoning.p + prev, st->reasoning.n - prev);
    return;
  }
  if (!st->have_reasoning) {
    st->have_reasoning = 1;
    fputs(C_THINK_H, stderr);
    fputs("  thinking", stderr);
    fputs(C_RST, stderr);
    fputc('\n', stderr);
    fputs(C_THINK, stderr);
    st->thinking_open = 1;
    st->tindent = 1;
  }
  size_t prev = st->reasoning.n;
  jdec(&st->reasoning, v, n);
  think_put(st, st->reasoning.p + prev, st->reasoning.n - prev);
  fflush(stderr);
  st->need_nl = 1;
}

/* Release one conversation entry, including any tool calls it carries. */
void msg_free(Msg *m) {
  free(m->role);
  free(m->content);
  free(m->tool_call_id);
  if (m->tcs) {
    for (int i = 0; i < m->ntc; i++) {
      free(m->tcs[i].id);
      free(m->tcs[i].name);
      buf_free(&m->tcs[i].args);
    }
    free(m->tcs);
  }
  memset(m, 0, sizeof *m);
}

void stream_free(Stream *st) {
  buf_free(&st->content);
  buf_free(&st->reasoning);
  buf_free(&st->line);
  buf_free(&st->raw);
  buf_free(&st->tword);
  for (int i = 0; i < st->ntc; i++) {
    free(st->tc[i].id);
    free(st->tc[i].name);
    buf_free(&st->tc[i].args);
  }
}

/* Emit whatever appending produced since prev, and close the reasoning block
   on the first visible content. */
static void content_emit(Stream *st, size_t prev) {
  if (st->content.n <= prev) return;
  if (!st->have_content) {
    st->have_content = 1;
    thinking_close(st);
  }
  fwrite(st->content.p + prev, 1, st->content.n - prev, stdout);
  fflush(stdout);
}

static void handle_chunk(Stream *st, const char *j) {
  const char *v;
  size_t n;
  st->t_last = now_s();

  /* DeepSeek's own field is reasoning_content; OpenRouter normalises the same
     stream to "reasoning". */
  if (jfield(j, "\"reasoning_content\":", &v, &n) ||
      jfield(j, "\"reasoning\":", &v, &n))
    show_reasoning(st, v, n);

  /* content is a plain string in the usual SSE delta, but it can also be an
     array of parts ({"type":"text","text":...}) in non-streaming or multimodal
     responses. Read both, so a real answer is never taken for an empty one. */
  if (jfield(j, "\"content\":", &v, &n)) {
    size_t prev = st->content.n;
    jdec(&st->content, v, n);
    content_emit(st, prev);
  } else {
    const char *cv = jkey(j, "\"content\":");
    if (cv && *cv == '[') {
      size_t prev = st->content.n;
      const char *t = cv;
      while ((t = jfield(t, "\"text\":", &v, &n)) != NULL)
        jdec(&st->content, v, n);
      content_emit(st, prev);
    }
  }

  /* A single delta may carry several calls: walk every "index" and read
     id/name/arguments out of that call's own slice of the delta. */
  const char *tc = strstr(j, "\"tool_calls\":");
  if (tc) {
    const char *end = j + strlen(j);
    const char *ip = strstr(tc, "\"index\":");
    for (;;) {
      int idx = 0;
      const char *seg_end;
      if (ip) {
        idx = (int)strtol(ip + 8, NULL, 10);
        const char *next = strstr(ip + 8, "\"index\":");
        seg_end = next ? next : end;
      } else {
        seg_end = end; /* no index at all: the whole delta is one call */
      }

      if (idx < 0) idx = 0;
      if (idx >= MAX_TOOL_CALLS) {
        st->overflow = 1;
        return;
      }
      while (st->ntc <= idx) memset(&st->tc[st->ntc++], 0, sizeof(ToolCall));
      ToolCall *t = &st->tc[idx];

      char *seg = strndup(ip ? ip : tc, (size_t)(seg_end - (ip ? ip : tc)));
      if (!seg) die("out of memory");
      if (!t->id && jfield(seg, "\"id\":", &v, &n)) {
        buf b = {0};
        jdec(&b, v, n);
        t->id = b.p ? b.p : xstrdup("");
      }
      if (!t->name && jfield(seg, "\"name\":", &v, &n)) {
        buf b = {0};
        jdec(&b, v, n);
        t->name = b.p ? b.p : xstrdup("");
      }
      if (jfield(seg, "\"arguments\":", &v, &n)) buf_add(&t->args, v, n);
      free(seg);

      if (!ip || !strstr(ip + 8, "\"index\":")) break;
      ip = strstr(ip + 8, "\"index\":");
    }
  }

  if (jfield(j, "\"finish_reason\":", &v, &n)) {
    buf b = {0};
    jdec(&b, v, n);
    snprintf(st->finish_reason, sizeof st->finish_reason, "%s", b.p ? b.p : "");
    buf_free(&b);
  }

  const char *u = jkey(j, "\"usage\":");
  if (u && *u == '{') {
    st->have_usage = 1;
    st->ptok = jnum(u, "\"prompt_tokens\":", st->ptok);
    st->ctok = jnum(u, "\"completion_tokens\":", st->ctok);
    st->rtok = jnum(u, "\"reasoning_tokens\":", st->rtok);
    st->cached = jnum(u, "\"cached_tokens\":", st->cached);
    st->cost = jdbl(u, "\"cost\":", st->cost);
  }
}

static void handle_line(Stream *st) {
  if (st->line.n == 0 || !st->line.p) return;
  if (st->line.p[st->line.n - 1] == '\r') st->line.n--;
  st->line.p[st->line.n] = 0;

  if (st->line.n >= 6 && !memcmp(st->line.p, "data: ", 6)) {
    const char *j = st->line.p + 6;
    if (!strcmp(j, "[DONE]")) {
      st->done = 1;
      return;
    }
    if (!st->t_first) st->t_first = now_s();
    if (*j == '{') handle_chunk(st, j);
    return;
  }
  if (st->line.n >= 6 && !memcmp(st->line.p, "event:", 6)) return;
  if (st->line.p[0] == ':') return; /* SSE comment / keepalive */
  buf_add(&st->raw, st->line.p, st->line.n);
  buf_addc(&st->raw, '\n');
}

static size_t sse_write(char *ptr, size_t sz, size_t nm, void *ud);

int api_init(const char *base, const char *key, int quiet) {
  g_curl = curl_easy_init();
  if (!g_curl) die("curl_easy_init failed");
  g_multi = curl_multi_init();
  if (!g_multi) die("curl_multi_init failed");

  static char auth[1024];
  snprintf(auth, sizeof auth, "Authorization: Bearer %s", key);
  struct curl_slist *h = NULL;
  h = curl_slist_append(h, "Content-Type: application/json");
  h = curl_slist_append(h, "Accept: text/event-stream");
  h = curl_slist_append(h, auth);

  static char url[1024];
  snprintf(url, sizeof url, "%s/chat/completions", base);

  curl_easy_setopt(g_curl, CURLOPT_URL, url);
  curl_easy_setopt(g_curl, CURLOPT_HTTPHEADER, h);
  curl_easy_setopt(g_curl, CURLOPT_POST, 1L);
  curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, sse_write);
  curl_easy_setopt(g_curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(g_curl, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(g_curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
  curl_easy_setopt(g_curl, CURLOPT_BUFFERSIZE, (long)(1 << 16));
  curl_easy_setopt(g_curl, CURLOPT_TCP_FASTOPEN, 1L);
  /* Abort a stream that stops delivering: a provider that accepts the request
     then goes silent must not pin the client until the user kills it. Under
     1 byte/s for 60s is a stalled connection, not a slow model; the hard cap
     bounds a stream that dribbles just enough to reset the low-speed clock. */
  curl_easy_setopt(g_curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(g_curl, CURLOPT_LOW_SPEED_TIME, 60L);
  curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, 600L);
  g_quiet = quiet;
  return 0;
}

const char *model_pick(const char *envval, const char *def) {
  return (envval && *envval) ? envval : def;
}

const char *model_id(void) {
  static const char *cached;
  if (!cached) cached = model_pick(getenv("CHAT_MODEL"), MODEL_ID);
  return cached;
}

const char *model_name(void) {
  static const char *cached;
  if (!cached)
    /* $CHAT_MODEL_NAME wins; else, so the label is never stale, fall back to
       the overridden id if $CHAT_MODEL set one, and only then to MODEL_NAME. */
    cached = model_pick(getenv("CHAT_MODEL_NAME"),
                        model_pick(getenv("CHAT_MODEL"), MODEL_NAME));
  return cached;
}

/* Feed raw SSE bytes: split on newlines and hand each complete line to
   handle_line. Exposed so the offline unit tests can drive the parser without
   a socket; the curl write callback is a thin wrapper over it. */
void sse_feed(Stream *st, const char *ptr, size_t n) {
  while (n) {
    const char *nl = memchr(ptr, '\n', n);
    size_t chunk = nl ? (size_t)(nl - ptr) : n;
    if (chunk) buf_add(&st->line, ptr, chunk);
    if (!nl) break;
    handle_line(st);
    st->line.n = 0;
    if (st->line.p) st->line.p[0] = 0;
    ptr += chunk + 1;
    n -= chunk + 1;
  }
}

static size_t sse_write(char *ptr, size_t sz, size_t nm, void *ud) {
  sse_feed(ud, ptr, sz * nm);
  return sz * nm;
}

/* Append the OpenRouter \"provider\" object pinning the upstream list (csv),
   or nothing when csv is empty. allow_fallbacks stays true so a down provider
   fails over instead of erroring. Exposed so the unit tests can check the
   shape without a socket. */
void providers_json(buf *o, const char *csv) {
  if (!csv || !*csv) return;
  buf_adds(o, ",\"provider\":{\"order\":[");
  int first = 1;
  for (const char *p = csv; *p;) {
    const char *e = p;
    while (*e && *e != ',') e++;
    if (e > p) {
      if (!first) buf_addc(o, ',');
      buf_addc(o, '"');
      buf_add(o, p, (size_t)(e - p));
      buf_addc(o, '"');
      first = 0;
    }
    p = *e ? e + 1 : e;
  }
  buf_adds(o, "],\"allow_fallbacks\":true}");
}

/* Serialize the tool catalog: the "tools" array of the request body. Kept as
   its own function so a unit test can brace-check it without a socket.

   bash is always advertised. herdr appears only when a Herdr actually wraps
   this agent (backend() != BK_NONE): inside the CLI it drives `herdr`, inside
   the desktop app it drives `herdr-app`/`hc`. With no Herdr around, offering
   the tool would only invite calls that cannot work. */
void tools_json(buf *o) {
  buf_addc(o, '[');
  /* bash: the shell. */
  buf_adds(o, "{\"type\":\"function\",\"function\":{\"name\":\"bash\",");
  buf_adds(o, "\"description\":\"");
  json_escape(o, bash_tool_desc(), strlen(bash_tool_desc()));
  buf_adds(o, "\",\"parameters\":");
  bash_tool_params(o);
  buf_adds(o, "}}");
  /* herdr: panes and agents. Registered as its own tool, not a PATH helper,
     so the model sees it in the schema every turn and actually reaches for it
     (the lesson from brave). */
  Backend b = backend();
  if (b != BK_NONE) {
    buf_adds(o, ",{\"type\":\"function\",\"function\":{\"name\":\"herdr\",");
    buf_adds(o, "\"description\":\"");
    const char *d = herdr_tool_desc_b(b);
    json_escape(o, d, strlen(d));
    buf_adds(o, "\",\"parameters\":");
    herdr_tool_params_b(o, b);
    buf_adds(o, "}}");
  }
  buf_addc(o, ']');
}

/* One message as JSON. Shared by the wire request and the -v dump so both
   emit byte-identical bytes: reasoning_content is never sent back (the API
   rejects it in input, and where it is accepted it doubles the input tokens). */
static void msg_json(buf *o, const Msg *m) {
  buf_adds(o, "{\"role\":\"");
  buf_adds(o, m->role);
  buf_addc(o, '"');
  if (m->content) {
    buf_adds(o, ",\"content\":\"");
    json_escape(o, m->content, strlen(m->content));
    buf_addc(o, '"');
  } else {
    buf_adds(o, ",\"content\":null");
  }
  if (m->tcs && m->ntc) {
    buf_adds(o, ",\"tool_calls\":[");
    for (int k = 0; k < m->ntc; k++) {
      ToolCall *t = &m->tcs[k];
      if (k) buf_addc(o, ',');
      buf_adds(o, "{\"id\":\"");
      json_escape(o, t->id ? t->id : "", t->id ? strlen(t->id) : 0);
      buf_adds(o, "\",\"type\":\"function\",\"function\":{\"name\":\"");
      json_escape(o, t->name ? t->name : "bash", t->name ? strlen(t->name) : 4);
      buf_adds(o, "\",\"arguments\":\"");
      buf_add(o, t->args.p ? t->args.p : "", t->args.n); /* already escaped */
      buf_adds(o, "\"}}");
    }
    buf_addc(o, ']');
  }
  if (m->tool_call_id) {
    buf_adds(o, ",\"tool_call_id\":\"");
    json_escape(o, m->tool_call_id, strlen(m->tool_call_id));
    buf_addc(o, '"');
  }
  buf_addc(o, '}');
}

/* The request's fixed prefix: model, stream options, provider pin, and the
   opening of "messages". Everything before the first message. Shared by the
   wire request and the dump (see DEFAULT_PROVIDERS in api.h). */
static void request_prologue(buf *o) {
  buf_adds(o, "{\"model\":\"");
  { /* escaped: $CHAT_MODEL is user input and the id sits inside a JSON string */
    const char *mid = model_id();
    json_escape(o, mid, strlen(mid));
  }
  buf_adds(o, "\",\"stream\":true,"
              "\"stream_options\":{\"include_usage\":true}");
  {
    const char *pv = getenv("CHAT_PROVIDERS");
    providers_json(o, pv ? pv : DEFAULT_PROVIDERS);
  }
  buf_adds(o, ",\"messages\":[");
}

/* The whole request body into g_body. The single place the wire bytes are
   assembled: stream_request() is the only caller that then *sends* them. */
static void request_body(const Msg *msgs, int nmsgs) {
  g_body.n = 0;
  if (g_body.p) g_body.p[0] = 0;
  request_prologue(&g_body);
  for (int i = 0; i < nmsgs; i++) {
    if (i) buf_addc(&g_body, ',');
    msg_json(&g_body, &msgs[i]);
  }
  buf_adds(&g_body, "],\"tools\":");
  tools_json(&g_body);
  buf_addc(&g_body, '}');
}

/* -v: print the request that would be sent, without sending it. The messages
   are capped at max_msgs (0 = all) so the system prompt and the first exchange
   are visible at the top; the tools array follows, unabridged. Pretty-printed
   JSON on out, so it reads and pipes to jq. */
void request_dump(const Msg *msgs, int nmsgs, int max_msgs, FILE *out) {
  int n = max_msgs > 0 && max_msgs < nmsgs ? max_msgs : nmsgs;
  buf req = {0};
  request_prologue(&req);
  for (int i = 0; i < n; i++) {
    if (i) buf_addc(&req, ',');
    msg_json(&req, &msgs[i]);
  }
  buf_adds(&req, "]}");
  buf pretty = {0};
  jpretty(&pretty, req.p ? req.p : "", req.n);
  fprintf(out, "%s\n", pretty.p ? pretty.p : "");
  buf_free(&pretty);

  buf tools = {0};
  tools_json(&tools);
  buf tpretty = {0};
  jpretty(&tpretty, tools.p ? tools.p : "", tools.n);
  fprintf(out, "tools:\n%s\n", tpretty.p ? tpretty.p : "");
  buf_free(&tpretty);
  buf_free(&tools);
  buf_free(&req);
}

int stream_request(Stream *st, const Msg *msgs, int nmsgs) {
  request_body(msgs, nmsgs);

  curl_easy_setopt(g_curl, CURLOPT_POSTFIELDS, g_body.p);  curl_easy_setopt(g_curl, CURLOPT_POSTFIELDS, g_body.p);
  curl_easy_setopt(g_curl, CURLOPT_POSTFIELDSIZE, (long)g_body.n);
  curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, st);

  CURLMcode mc = curl_multi_add_handle(g_multi, g_curl);
  if (mc != CURLM_OK) {
    ewf(C_ERR, "[curl] %s\n", curl_multi_strerror(mc));
    return -1;
  }

  int running = 1, cancelled = 0;
  CURLcode cerr = CURLE_OK;
  while (running && !cancelled) {
    mc = curl_multi_perform(g_multi, &running);
    if (mc != CURLM_OK) {
      ewf(C_ERR, "[curl] %s\n", curl_multi_strerror(mc));
      break;
    }
    if (!running) break;
    if (g_cancel) {
      cancelled = 1;
      break;
    }

    /* wait on the transfer, and on stdin so ESC lands mid-stream */
    struct curl_waitfd wfd;
    memset(&wfd, 0, sizeof wfd);
    unsigned nfd = 0;
    if (tty_raw()) {
      wfd.fd = 0;
      wfd.events = CURL_WAIT_POLLIN;
      nfd = 1;
    }
    int numfds = 0;
    status_tick(); /* animate the footer's busy light while waiting */
    mc = curl_multi_poll(g_multi, &wfd, nfd, 100, &numfds);
    if (mc != CURLM_OK) {
      ewf(C_ERR, "[curl] %s\n", curl_multi_strerror(mc));
      break;
    }
    if (g_cancel) {
      cancelled = 1;
      break;
    }
    if (nfd && (wfd.revents & CURL_WAIT_POLLIN)) {
      int esc = 0;
      key_poll(0, &esc);
      if (esc) cancelled = 1;
    }
  }
  /* The transfer's own result: read it off the multi stack before the handle
     is removed. A stalled stream lands here as CURLE_OPERATION_TIMEDOUT. */
  if (!cancelled && !running) {
    int left = 0;
    CURLMsg *m;
    while ((m = curl_multi_info_read(g_multi, &left))) {
      if (m->msg == CURLMSG_DONE && m->easy_handle == g_curl)
        cerr = m->data.result;
    }
  }
  curl_multi_remove_handle(g_multi, g_curl);
  if (st->line.n) handle_line(st); /* flush a final line sent without \n */
  st->done = 1;
  if (cancelled) return -2;

  long http = 0;
  curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &http);

  if (mc != CURLM_OK) return -1;
  if (cerr != CURLE_OK) {
    ewf(C_ERR, "[curl] %s\n", curl_easy_strerror(cerr));
    if (st->raw.n) fprintf(stderr, "%s\n", st->raw.p);
    else if (st->content.n) fprintf(stderr, "%s\n", st->content.p);
    return -1;
  }
  {
    const char *errm = "\"error\":";
    if (st->raw.p && strstr(st->raw.p, errm)) {
      /* an error body, whether or not the status said so */
      if (http == 200) ewf(C_ERR, "[http 200 with error]\n");
      if (st->raw.n) fprintf(stderr, "%s\n", st->raw.p);
      return -1;
    }
  }
  if (http != 200) {
    ewf(C_ERR, "[http %ld]\n", http);
    if (st->raw.n) fprintf(stderr, "%s\n", st->raw.p);
    else if (st->content.n) fprintf(stderr, "%s\n", st->content.p);
    return -1;
  }
  return 0;
}
