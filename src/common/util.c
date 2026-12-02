#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int username_valid(const char *s)
{
    size_t n = strlen(s);
    if (n < 1 || n > USERNAME_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.')
            return 0;
    }
    return 1;
}

int parse_u32(const char *s, uint32_t *out)
{
    if (!s || !isdigit((unsigned char)s[0]))
        return -1;
    errno = 0;
    char *end;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0' || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

int parse_port(const char *s, uint16_t *out)
{
    uint32_t v;
    if (parse_u32(s, &v) != 0 || v == 0 || v > 65535)
        return -1;
    *out = (uint16_t)v;
    return 0;
}

int parse_depends(const char *s, dep_ref_t *out, uint32_t max, uint32_t *n_out)
{
    uint32_t n = 0;
    const char *p = s;

    if (!s || !*s)
        return -1;

    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char tok[16];

        if (len == 0 || len >= sizeof tok || n >= max)
            return -1;
        memcpy(tok, p, len);
        tok[len] = '\0';

        dep_ref_t d = { 0, 0 };
        const char *num = tok;
        if (tok[0] == 'g' || tok[0] == 'G') {
            d.is_group = 1;
            num = tok + 1;
        }
        if (parse_u32(num, &d.id) != 0 || d.id == 0)
            return -1;
        out[n++] = d;

        if (!comma)
            break;
        p = comma + 1;
    }
    *n_out = n;
    return 0;
}

const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}
