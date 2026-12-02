/*
 * net.h - TCP sockets and message framing.
 *
 * There are two ways to move messages:
 *
 *  1. Blocking helpers (net_send_msg / net_recv_msg). Simple; good for the
 *     client or a worker thread that owns its socket. When several threads
 *     share one socket, hold a mutex around each net_send_* call so two
 *     messages never interleave.
 *
 *  2. Buffered connections (conn_t) for poll()/select() event loops, e.g.
 *     the scheduler. conn_read() pulls whatever bytes are available;
 *     conn_next_msg() pops complete messages; conn_send() queues output and
 *     writes as much as the socket takes. When conn_has_pending() is true,
 *     add POLLOUT for that fd and call conn_flush() when it's writable.
 *
 * SIGPIPE: call net_ignore_sigpipe() at startup in every program, so a
 * peer that disappears gives EPIPE instead of killing the process.
 * WORKER: ignored signals survive execvp(), so reset SIGPIPE to SIG_DFL in
 * the forked child before running the job.
 */
#ifndef OSN_NET_H
#define OSN_NET_H

#include <stddef.h>
#include <stdint.h>

#include "protocol.h"
#include "wire.h"

void net_ignore_sigpipe(void);

// Listening TCP socket on all interfaces, with SO_REUSEADDR. -1 on error.
int net_listen_tcp(uint16_t port, int backlog);

// Blocking connect to host:port (IPv4 or hostname). -1 on error.
int net_connect_tcp(const char *host, uint16_t port);

int net_set_nonblocking(int fd);
int net_set_nodelay(int fd);

// Peer IPv4 address as text, for logging. 0 on success.
int net_peer_ip(int fd, char *buf, size_t cap);

// 0 on success, -1 on error. Retries on EINTR and short writes.
int net_write_all(int fd, const void *p, size_t n);

// 1 = got n bytes, 0 = clean EOF before any byte, -1 = error/short EOF.
int net_read_all(int fd, void *p, size_t n);

// ---- Blocking message I/O ----
int net_send_msg(int fd, uint16_t type, const void *payload, uint32_t len);
int net_send_wbuf(int fd, uint16_t type, const wbuf_t *b); // fails if b->err

// 1 = message in *out (free with msg_free), 0 = peer closed, -1 = error.
int net_recv_msg(int fd, msg_t *out);

// ---- Buffered connections for event loops ----
typedef struct {
    int      fd;
    uint8_t *in;
    size_t   in_off, in_len, in_cap;
    uint8_t *out;
    size_t   out_off, out_len, out_cap;
} conn_t;

void conn_init(conn_t *c, int fd);
void conn_close(conn_t *c);  // closes fd, frees buffers

// One read(). 1 = ok (data or EAGAIN), 0 = peer closed, -1 = error.
int conn_read(conn_t *c);

/* 1 = complete message in *out (free with msg_free), 0 = need more bytes,
 * -1 = protocol error (bad magic/version/length): drop the connection. */
int conn_next_msg(conn_t *c, msg_t *out);

// Queue a message and try to write it. 0 = ok, -1 = error (drop conn).
int conn_send(conn_t *c, uint16_t type, const void *payload, uint32_t len);
int conn_send_wbuf(conn_t *c, uint16_t type, const wbuf_t *b);

// 1 = everything written, 0 = still pending, -1 = error.
int conn_flush(conn_t *c);
int conn_has_pending(const conn_t *c);

#endif // OSN_NET_H
