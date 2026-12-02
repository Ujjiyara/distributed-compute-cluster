#include "wire.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void wbuf_init(wbuf_t *b)
{
    memset(b, 0, sizeof *b);
}

void wbuf_free(wbuf_t *b)
{
    free(b->data);
    memset(b, 0, sizeof *b);
}

void wbuf_reset(wbuf_t *b)
{
    b->len = 0;
    b->err = 0;
}

static int wbuf_reserve(wbuf_t *b, size_t extra)
{
    if (b->err)
        return -1;
    if (extra > SIZE_MAX - b->len) {
        b->err = 1;
        return -1;
    }
    size_t need = b->len + extra;
    if (need <= b->cap)
        return 0;

    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    uint8_t *p = realloc(b->data, cap);
    if (!p) {
        b->err = 1;
        return -1;
    }
    b->data = p;
    b->cap = cap;
    return 0;
}

void wbuf_raw(wbuf_t *b, const void *p, size_t n)
{
    if (n == 0 || wbuf_reserve(b, n) != 0)
        return;
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void wbuf_u8(wbuf_t *b, uint8_t v)
{
    wbuf_raw(b, &v, 1);
}

void wbuf_u16(wbuf_t *b, uint16_t v)
{
    uint8_t t[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    wbuf_raw(b, t, sizeof t);
}

void wbuf_u32(wbuf_t *b, uint32_t v)
{
    uint8_t t[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 8), (uint8_t)v };
    wbuf_raw(b, t, sizeof t);
}

void wbuf_u64(wbuf_t *b, uint64_t v)
{
    wbuf_u32(b, (uint32_t)(v >> 32));
    wbuf_u32(b, (uint32_t)v);
}

void wbuf_i32(wbuf_t *b, int32_t v)
{
    wbuf_u32(b, (uint32_t)v);
}

void wbuf_bytes(wbuf_t *b, const void *p, size_t n)
{
    if (n > UINT32_MAX) {
        b->err = 1;
        return;
    }
    wbuf_u32(b, (uint32_t)n);
    wbuf_raw(b, p, n);
}

void wbuf_str(wbuf_t *b, const char *s)
{
    wbuf_bytes(b, s, s ? strlen(s) : 0);
}

void wbuf_printf(wbuf_t *b, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->err = 1;
        return;
    }
    // vsnprintf writes a NUL, so reserve one extra byte and then drop it.
    if (wbuf_reserve(b, (size_t)n + 1) != 0)
        return;
    va_start(ap, fmt);
    vsnprintf((char *)b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void rbuf_init(rbuf_t *r, const void *p, size_t len)
{
    r->p = p;
    r->len = len;
    r->pos = 0;
    r->err = 0;
}

static const uint8_t *rbuf_take(rbuf_t *r, size_t n)
{
    if (r->err || n > r->len - r->pos) {
        r->err = 1;
        return NULL;
    }
    const uint8_t *p = r->p + r->pos;
    r->pos += n;
    return p;
}

uint8_t rbuf_u8(rbuf_t *r)
{
    const uint8_t *p = rbuf_take(r, 1);
    return p ? p[0] : 0;
}

uint16_t rbuf_u16(rbuf_t *r)
{
    const uint8_t *p = rbuf_take(r, 2);
    return p ? (uint16_t)((p[0] << 8) | p[1]) : 0;
}

uint32_t rbuf_u32(rbuf_t *r)
{
    const uint8_t *p = rbuf_take(r, 4);
    if (!p)
        return 0;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

uint64_t rbuf_u64(rbuf_t *r)
{
    uint64_t hi = rbuf_u32(r);
    uint64_t lo = rbuf_u32(r);
    return (hi << 32) | lo;
}

int32_t rbuf_i32(rbuf_t *r)
{
    return (int32_t)rbuf_u32(r);
}

const uint8_t *rbuf_bytes(rbuf_t *r, uint32_t *len_out)
{
    uint32_t n = rbuf_u32(r);
    const uint8_t *p = rbuf_take(r, n);
    *len_out = p ? n : 0;
    return p;
}

int rbuf_str(rbuf_t *r, char *dst, size_t cap)
{
    uint32_t n;
    const uint8_t *p = rbuf_bytes(r, &n);

    if (cap > 0)
        dst[0] = '\0';
    if (!p)
        return -1;
    if ((size_t)n >= cap) {
        r->err = 1;
        return -1;
    }
    memcpy(dst, p, n);
    dst[n] = '\0';
    return 0;
}

int rbuf_done(const rbuf_t *r)
{
    return !r->err && r->pos == r->len;
}
