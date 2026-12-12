/* sha256.h -- SHA-256, for the OSC 7577 resume report the native Herdr
   terminal authenticates with. Small and self-contained: the protocol
   hashes a short ASCII body, nothing more. */
#ifndef CHAT_SHA256_H
#define CHAT_SHA256_H

#include <stddef.h>

/* Lowercase hex SHA-256 of data[0,n) into out (65 bytes: 64 hex + NUL). */
void sha256_hex(const void *data, size_t n, char out[65]);

#endif
