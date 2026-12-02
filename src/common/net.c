#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CONN_READ_CHUNK  (64 * 1024)
// A slow or stuck peer must not make the scheduler buffer without limit.
#define CONN_MAX_OUT     ((size_t)PROTO_MAX_PAYLOAD * 2)

void net_ignore_sigpipe(void)
{
    signal(SIGPIPE, SIG_IGN);
}

int net_listen_tcp(uint16_t port, int backlog)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 ||
        listen(fd, backlog) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int net_connect_tcp(const char *host, uint16_t port)
{
    char portstr[8];
    snprintf(portstr, sizeof portstr, "%u", (unsigned)port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0)
        return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0)
        net_set_nodelay(fd);
    return fd;
}

int net_set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int net_set_nodelay(int fd)
{
    int on = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
}

int net_peer_ip(int fd, char *buf, size_t cap)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    if (getpeername(fd, (struct sockaddr *)&addr, &len) < 0)
        return -1;
    return inet_ntop(AF_INET, &addr.sin_addr, buf, (socklen_t)cap) ? 0 : -1;
}

int net_write_all(int fd, const void *p, size_t n)
{
    const uint8_t *s = p;
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

int net_read_all(int fd, void *p, size_t n)
{
    uint8_t *d = p;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, d + got, n - got);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            return got == 0 ? 0 : -1;
        got += (size_t)r;
    }
    return 1;
}

// ---- Header ----

static void header_encode(uint8_t h[PROTO_HEADER_SIZE], uint16_t type, uint32_t len)
{
    uint32_t magic = PROTO_MAGIC;
    h[0] = (uint8_t)(magic >> 24);
    h[1] = (uint8_t)(magic >> 16);
    h[2] = (uint8_t)(magic >> 8);
    h[3] = (uint8_t)magic;
    h[4] = PROTO_VERSION;
    h[5] = 0;
    h[6] = (uint8_t)(type >> 8);
    h[7] = (uint8_t)type;
    h[8] = (uint8_t)(len >> 24);
    h[9] = (uint8_t)(len >> 16);
    h[10] = (uint8_t)(len >> 8);
    h[11] = (uint8_t)len;
}

// 0 ok, -1 invalid header.
static int header_decode(const uint8_t h[PROTO_HEADER_SIZE], uint16_t *type, uint32_t *len)
{
    uint32_t magic = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) |
                     ((uint32_t)h[2] << 8) | (uint32_t)h[3];
    if (magic != PROTO_MAGIC || h[4] != PROTO_VERSION)
        return -1;
    *type = (uint16_t)((h[6] << 8) | h[7]);
    *len = ((uint32_t)h[8] << 24) | ((uint32_t)h[9] << 16) |
           ((uint32_t)h[10] << 8) | (uint32_t)h[11];
    return *len <= PROTO_MAX_PAYLOAD ? 0 : -1;
}

// ---- Blocking message I/O ----

int net_send_msg(int fd, uint16_t type, const void *payload, uint32_t len)
{
    if (len > PROTO_MAX_PAYLOAD)
        return -1;
    uint8_t h[PROTO_HEADER_SIZE];
    header_encode(h, type, len);
    if (net_write_all(fd, h, sizeof h) < 0)
        return -1;
    if (len > 0 && net_write_all(fd, payload, len) < 0)
        return -1;
    return 0;
}

int net_send_wbuf(int fd, uint16_t type, const wbuf_t *b)
{
    if (b->err || b->len > PROTO_MAX_PAYLOAD)
        return -1;
    return net_send_msg(fd, type, b->data, (uint32_t)b->len);
}

int net_recv_msg(int fd, msg_t *out)
{
    uint8_t h[PROTO_HEADER_SIZE];
    memset(out, 0, sizeof *out);

    int rc = net_read_all(fd, h, sizeof h);
    if (rc <= 0)
        return rc;
    if (header_decode(h, &out->type, &out->len) < 0)
        return -1;

    out->payload = malloc(out->len ? out->len : 1);
    if (!out->payload)
        return -1;
    if (out->len > 0 && net_read_all(fd, out->payload, out->len) != 1) {
        msg_free(out);
        return -1;
    }
    return 1;
}

// ---- Buffered connections ----

void conn_init(conn_t *c, int fd)
{
    memset(c, 0, sizeof *c);
    c->fd = fd;
}

void conn_close(conn_t *c)
{
    if (c->fd >= 0)
        close(c->fd);
    free(c->in);
    free(c->out);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

// Grow *buf so it can hold `need` bytes.
static int buf_reserve(uint8_t **buf, size_t *cap, size_t need)
{
    if (need <= *cap)
        return 0;
    size_t ncap = *cap ? *cap : CONN_READ_CHUNK;
    while (ncap < need)
        ncap *= 2;
    uint8_t *p = realloc(*buf, ncap);
    if (!p)
        return -1;
    *buf = p;
    *cap = ncap;
    return 0;
}

int conn_read(conn_t *c)
{
    // Drop bytes already handed out as messages.
    if (c->in_off > 0) {
        memmove(c->in, c->in + c->in_off, c->in_len - c->in_off);
        c->in_len -= c->in_off;
        c->in_off = 0;
    }
    if (buf_reserve(&c->in, &c->in_cap, c->in_len + CONN_READ_CHUNK) < 0)
        return -1;

    ssize_t n = read(c->fd, c->in + c->in_len, c->in_cap - c->in_len);
    if (n > 0) {
        c->in_len += (size_t)n;
        return 1;
    }
    if (n == 0)
        return 0;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return 1;
    return -1;
}

int conn_next_msg(conn_t *c, msg_t *out)
{
    memset(out, 0, sizeof *out);

    size_t avail = c->in_len - c->in_off;
    if (avail < PROTO_HEADER_SIZE)
        return 0;

    const uint8_t *h = c->in + c->in_off;
    uint16_t type;
    uint32_t len;
    if (header_decode(h, &type, &len) < 0)
        return -1;
    if (avail < PROTO_HEADER_SIZE + (size_t)len)
        return 0;

    out->payload = malloc(len ? len : 1);
    if (!out->payload)
        return -1;
    memcpy(out->payload, h + PROTO_HEADER_SIZE, len);
    out->type = type;
    out->len = len;
    c->in_off += PROTO_HEADER_SIZE + (size_t)len;
    if (c->in_off == c->in_len)
        c->in_off = c->in_len = 0;
    return 1;
}

int conn_send(conn_t *c, uint16_t type, const void *payload, uint32_t len)
{
    if (len > PROTO_MAX_PAYLOAD)
        return -1;

    if (c->out_off > 0) {
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
    }
    size_t need = c->out_len + PROTO_HEADER_SIZE + (size_t)len;
    if (need > CONN_MAX_OUT)
        return -1;
    if (buf_reserve(&c->out, &c->out_cap, need) < 0)
        return -1;

    header_encode(c->out + c->out_len, type, len);
    c->out_len += PROTO_HEADER_SIZE;
    if (len > 0) {
        memcpy(c->out + c->out_len, payload, len);
        c->out_len += len;
    }
    return conn_flush(c) < 0 ? -1 : 0;
}

int conn_send_wbuf(conn_t *c, uint16_t type, const wbuf_t *b)
{
    if (b->err || b->len > PROTO_MAX_PAYLOAD)
        return -1;
    return conn_send(c, type, b->data, (uint32_t)b->len);
}

int conn_flush(conn_t *c)
{
    while (c->out_off < c->out_len) {
        ssize_t n = write(c->fd, c->out + c->out_off, c->out_len - c->out_off);
        if (n > 0) {
            c->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }
    c->out_off = c->out_len = 0;
    return 1;
}

int conn_has_pending(const conn_t *c)
{
    return c->out_off < c->out_len;
}
