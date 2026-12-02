/*
 * sha256.h - SHA-256 for identifying executables by content (Section 13).
 * Self-contained so nothing depends on OpenSSL being installed.
 */
#ifndef OSN_SHA256_H
#define OSN_SHA256_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"

#define SHA256_DIGEST_LEN 32

typedef struct {
    uint32_t state[8];
    uint64_t total_len;
    uint8_t  buf[64];
    size_t   buf_len;
} sha256_ctx_t;

void sha256_init(sha256_ctx_t *c);
void sha256_update(sha256_ctx_t *c, const void *data, size_t len);
void sha256_final(sha256_ctx_t *c, uint8_t digest[SHA256_DIGEST_LEN]);

// Lowercase hex helpers. out must hold HASH_HEX_LEN + 1 bytes.
void sha256_to_hex(const uint8_t digest[SHA256_DIGEST_LEN], char *out);
void sha256_buf_hex(const void *data, size_t len, char *out);
int  sha256_file_hex(const char *path, char *out);   // 0 ok, -1 on I/O error

#endif // OSN_SHA256_H
