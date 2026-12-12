/* util.h -- growable strings, allocation, time. No knowledge of the terminal,
   the API or the conversation. */
#ifndef CHAT_UTIL_H
#define CHAT_UTIL_H

#include <stddef.h>

/* A NUL-terminated byte buffer that grows. p is NULL while empty. */
typedef struct {
  char *p;
  size_t n, cap;
} buf;

void buf_add(buf *b, const char *s, size_t n);
void buf_adds(buf *b, const char *s);
void buf_addc(buf *b, char c);
void buf_insert(buf *b, size_t at, char c); /* insert one byte at at */
void buf_addf(buf *b, const char *fmt, ...);
void buf_copy(buf *dst, const buf *src);
void buf_free(buf *b);

char *xstrdup(const char *s);

/* First "NAME=value" in a dotenv-style file, quotes stripped. NULL if absent. */
char *env_file_get(const char *path, const char *name);

void die(const char *fmt, ...);

/* Fill buf[0,n) with n bytes from the OS CSPRNG (getrandom, then
   /dev/urandom). Returns 0 on success, -1 if no source is available. */
int rand_bytes(void *buf, size_t n);

/* Absolute path to this process's own executable (resolve /proc/self/exe
   once), or "" when it cannot be determined. Static; do not free. */
const char *self_exe_path(void);

/* 1 when `name` is found as an executable file on $PATH. */
int on_path(const char *name);
double now_s(void);

#endif
