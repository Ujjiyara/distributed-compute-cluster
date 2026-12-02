/*
 * wire.h - Byte-order-safe serialization buffers.
 *
 * All integers go out big-endian (network order). Strings and byte blobs
 * are a u32 length followed by the raw bytes, with no NUL terminator.
 *
 * Errors are sticky: once a write or read fails, `err` stays set and every
 * later call is a no-op, so you can encode or decode a whole message and
 * check `err` once at the end.
 */
#ifndef OSN_WIRE_H
#define OSN_WIRE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    int      err;
} wbuf_t;

void wbuf_init(wbuf_t *b);
void wbuf_free(wbuf_t *b);
void wbuf_reset(wbuf_t *b);   // keep the allocation, drop the contents

void wbuf_raw(wbuf_t *b, const void *p, size_t n);   // no length prefix
void wbuf_u8(wbuf_t *b, uint8_t v);
void wbuf_u16(wbuf_t *b, uint16_t v);
void wbuf_u32(wbuf_t *b, uint32_t v);
void wbuf_u64(wbuf_t *b, uint64_t v);
void wbuf_i32(wbuf_t *b, int32_t v);
void wbuf_bytes(wbuf_t *b, const void *p, size_t n); // u32 len + bytes
void wbuf_str(wbuf_t *b, const char *s);             // NULL encodes as ""

/* Append formatted text with no length prefix and no NUL, for building
 * human-readable replies (status, nodes, crons). */
void wbuf_printf(wbuf_t *b, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

typedef struct {
    const uint8_t *p;
    size_t         len;
    size_t         pos;
    int            err;
} rbuf_t;

void     rbuf_init(rbuf_t *r, const void *p, size_t len);
uint8_t  rbuf_u8(rbuf_t *r);
uint16_t rbuf_u16(rbuf_t *r);
uint32_t rbuf_u32(rbuf_t *r);
uint64_t rbuf_u64(rbuf_t *r);
int32_t  rbuf_i32(rbuf_t *r);

// Zero-copy: returns a pointer into the buffer, valid as long as it is.
const uint8_t *rbuf_bytes(rbuf_t *r, uint32_t *len_out);

// Copies into dst and NUL-terminates. Fails if it doesn't fit in cap.
int rbuf_str(rbuf_t *r, char *dst, size_t cap);

// 1 if every read succeeded and the whole buffer was consumed.
int rbuf_done(const rbuf_t *r);

#endif // OSN_WIRE_H
