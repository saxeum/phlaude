/* json.h -- just enough JSON to read the API's stream and write a request.
   Not a parser: the shapes are known, so it finds keys and decodes strings. */
#ifndef CHAT_JSON_H
#define CHAT_JSON_H

#include <stddef.h>

#include "util.h"

/* Decode n bytes of an already-delimited JSON string body into o. */
void jdec(buf *o, const char *s, size_t n);

/* Escape s for use inside a JSON string literal. */
void json_escape(buf *o, const char *s, size_t n);

/* Re-indent the compact JSON we emit, for human-readable dumps (-v). */
void jpretty(buf *o, const char *s, size_t n);

/* Value text after "key": with whitespace skipped (still escaped for strings).
   NULL when the key is absent. */
const char *jkey(const char *j, const char *pat);

/* Number after a key; dflt when absent. */
long jnum(const char *j, const char *pat, long dflt);
double jdbl(const char *j, const char *pat, double dflt);

/* The string body of "key", as a pointer into j plus its length. NULL when
   the key is absent or its value is not a string. */
const char *jfield(const char *j, const char *pat, const char **val, size_t *len);

#endif
