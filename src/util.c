/* util.c -- growable strings, allocation, time. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "util.h"

void die(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fputs("chat: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
  exit(1);
}

void buf_reserve(buf *b, size_t need) {
  if (need > SIZE_MAX / 2) die("string too large"); /* keeps the sum below */
  if (b->n + need + 1 <= b->cap) return;
  size_t nc = b->cap ? b->cap : 4096;
  while (nc < b->n + need + 1) nc *= 2;
  b->p = realloc(b->p, nc);
  if (!b->p) die("out of memory");
  b->cap = nc;
}

void buf_add(buf *b, const char *s, size_t n) {
  if (!n) return;
  buf_reserve(b, n);
  memcpy(b->p + b->n, s, n);
  b->n += n;
  b->p[b->n] = 0;
}

void buf_adds(buf *b, const char *s) { buf_add(b, s, strlen(s)); }

void buf_copy(buf *dst, const buf *src) {
  if (src && src->n) buf_add(dst, src->p, src->n);
}

void buf_addc(buf *b, char c) {
  buf_reserve(b, 1);
  b->p[b->n++] = c;
  b->p[b->n] = 0;
}

/* Insert one byte at `at` (clamped to the end), shifting the tail right. */
void buf_insert(buf *b, size_t at, char c) {
  if (at > b->n) at = b->n;
  buf_reserve(b, 1);
  memmove(b->p + at + 1, b->p + at, b->n - at);
  b->p[at] = c;
  b->n++;
  b->p[b->n] = 0;
}

void buf_addf(buf *b, const char *fmt, ...) {
  char tmp[512];
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if (n < 0) { va_end(ap2); return; }
  if ((size_t)n < sizeof tmp) {
    va_end(ap2);
    buf_add(b, tmp, (size_t)n);
    return;
  }
  buf_reserve(b, (size_t)n); /* grew the buffer: now it fits */
  vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap2);
  b->n += (size_t)n;
  va_end(ap2);
}

void buf_free(buf *b) {
  if (b->p) free(b->p);
  b->p = NULL;
  b->n = b->cap = 0;
}

char *xstrdup(const char *s) {
  char *p = strdup(s);
  if (!p) die("out of memory");
  return p;
}

double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* The first NAME=value in a dotenv file, with optional export, quotes and
   trailing whitespace removed. */
char *env_file_get(const char *path, const char *name) {
  FILE *f = fopen(path, "r");
  if (!f) return NULL;
  char *line = NULL, *ret = NULL;
  size_t cap = 0, nl = strlen(name);
  while (getline(&line, &cap, f) > 0) {
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '#') continue;
    if (!strncmp(p, "export ", 7)) p += 7;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, name, nl) || p[nl] != '=') continue;
    char *v = p + nl + 1;
    size_t vn = strlen(v);
    while (vn && strchr(" \t\r\n", v[vn - 1])) v[--vn] = 0;
    if (*v == '"' || *v == '\'') {
      char q = *v++;
      vn = strlen(v);
      if (vn && v[vn - 1] == q) v[vn - 1] = 0;
    }
    if (*v) ret = xstrdup(v);
    break;
  }
  free(line);
  fclose(f);
  return ret;
}
