/* json.c -- read the API's stream, write its requests. */
#include <stdlib.h>
#include <string.h>

#include "json.h"

static void put_utf8(buf *o, unsigned cp) {
  char t[4];
  if (cp < 0x80) {
    t[0] = (char)cp;
    buf_add(o, t, 1);
  } else if (cp < 0x800) {
    t[0] = (char)(0xC0 | (cp >> 6));
    t[1] = (char)(0x80 | (cp & 0x3F));
    buf_add(o, t, 2);
  } else if (cp < 0x10000) {
    t[0] = (char)(0xE0 | (cp >> 12));
    t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    t[2] = (char)(0x80 | (cp & 0x3F));
    buf_add(o, t, 3);
  } else {
    t[0] = (char)(0xF0 | (cp >> 18));
    t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    t[3] = (char)(0x80 | (cp & 0x3F));
    buf_add(o, t, 4);
  }
}

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return 0;
}

/* Decode n bytes of an already-delimited JSON string body into o. */
void jdec(buf *o, const char *s, size_t n) {
  const char *e = s + n;
  while (s < e) {
    unsigned char c = (unsigned char)*s++;
    if (c != '\\') {
      buf_addc(o, (char)c);
      continue;
    }
    if (s >= e) break;
    char esc = *s++;
    switch (esc) {
      case 'n': buf_addc(o, '\n'); break;
      case 't': buf_addc(o, '\t'); break;
      case 'r': buf_addc(o, '\r'); break;
      case 'b': buf_addc(o, '\b'); break;
      case 'f': buf_addc(o, '\f'); break;
      case '"': case '\\': case '/': buf_addc(o, esc); break;
      case 'u': {
        unsigned cp = 0;
        for (int k = 0; k < 4 && s < e; k++) cp = cp * 16u + (unsigned)hexval(*s++);
        if (cp >= 0xD800 && cp <= 0xDBFF && e - s >= 6 && s[0] == '\\' && s[1] == 'u') {
          unsigned lo = 0;
          for (int k = 0; k < 4; k++) lo = lo * 16u + (unsigned)hexval(s[2 + k]);
          if (lo >= 0xDC00 && lo <= 0xDFFF) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
            s += 6;
          }
        }
        put_utf8(o, cp);
        break;
      }
      default: buf_addc(o, esc);
    }
  }
}

/* q points at an opening quote; returns the byte just past the closing one. */
static const char *jspan(const char *q, size_t *len) {
  if (!q || *q != '"') return NULL;
  const char *p = q + 1;
  while (*p) {
    if (*p == '\\') {
      if (!p[1]) return NULL;
      p += 2;
      continue;
    }
    if (*p == '"') {
      *len = (size_t)(p - q - 1);
      return p + 1;
    }
    p++;
  }
  return NULL;
}

/* Value part of a key, with whitespace after the colon skipped. */
const char *jkey(const char *j, const char *pat) {
  const char *p = strstr(j, pat);
  if (!p) return NULL;
  p += strlen(pat);
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  return p;
}

/* pat is like "\"content\":"; val/len receive the raw (still escaped) body. */
const char *jfield(const char *j, const char *pat, const char **val, size_t *len) {
  const char *p = strstr(j, pat);
  if (!p) return NULL;
  const char *v = p + strlen(pat);
  while (*v == ' ' || *v == '\t') v++;
  if (*v != '"') return NULL;
  const char *end = jspan(v, len);
  if (!end) return NULL;
  if (val) *val = v + 1;
  return end;
}

double jdbl(const char *j, const char *pat, double dflt) {
  const char *p = strstr(j, pat);
  if (!p) return dflt;
  return strtod(p + strlen(pat), NULL);
}

long jnum(const char *j, const char *pat, long dflt) {
  const char *p = strstr(j, pat);
  if (!p) return dflt;
  return strtol(p + strlen(pat), NULL, 10);
}

void json_escape(buf *o, const char *s, size_t n) {
  const char *e = s + n;
  while (s < e) {
    unsigned char c = (unsigned char)*s++;
    switch (c) {
      case '"': buf_add(o, "\\\"", 2); break;
      case '\\': buf_add(o, "\\\\", 2); break;
      case '\n': buf_add(o, "\\n", 2); break;
      case '\r': buf_add(o, "\\r", 2); break;
      case '\t': buf_add(o, "\\t", 2); break;
      case '\b': buf_add(o, "\\b", 2); break;
      case '\f': buf_add(o, "\\f", 2); break;
      default:
        if (c < 0x20) buf_addf(o, "\\u%04x", c);
        else buf_addc(o, (char)c);
    }
  }
}
