/*
 * server.c - The scheduler's single event loop (Section 4A).
 *
 * One thread polls the TCP listening socket, the UDP discovery socket and
 * every connection. Nothing here blocks: sockets are non-blocking, output
 * is queued in conn_t, and the poll() timeout is short so heartbeat
 * timers, cron and the scheduling pass run on time.
 *
 * A new TCP connection is "pending" until its first message says what it
 * is: CLIENT_HELLO hands it to clients.c, WORKER_REGISTER to workers.c.
 *
 * Handlers can make a client or worker disappear (disconnect), so the
 * loop never keeps pointers across a handler call: it remembers ids and
 * looks them up again with client_find() / worker_find().
 */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "discovery.h"
#include "sched.h"
#include "util.h"

#define MAX_PENDING         64
#define PENDING_TIMEOUT_MS  10000   // must identify itself within this time
#define LISTEN_BACKLOG      64
#define MAX_POLL_FDS        (2 + MAX_PENDING + MAX_WORKERS + MAX_CLIENTS)

sched_state_t g_sched;

typedef struct {
    int      used;
    conn_t   conn;
    char     ip[64];
    uint64_t since_ms;
} pending_t;

typedef enum {
    SLOT_LISTEN,
    SLOT_DISCOVERY,
    SLOT_PENDING,
    SLOT_WORKER,
    SLOT_CLIENT
} slot_kind_t;

// What each pollfd entry refers to: a pending index or a worker/client id.
typedef struct {
    slot_kind_t kind;
    uint32_t    ref;
} slot_t;

static int           g_listen_fd = -1;
static int           g_discovery_fd = -1;
static pending_t     g_pending[MAX_PENDING];
static struct pollfd g_pfds[MAX_POLL_FDS];
static slot_t        g_slots[MAX_POLL_FDS];

// A worker that is still connected, or NULL.
static worker_t *live_worker(uint32_t id)
{
    worker_t *w = worker_find(id);
    return (w && w->conn.fd >= 0) ? w : NULL;
}

/* ------------------------- delivering messages ------------------------- */

/* Hand every complete buffered message to clients.c.
 * Returns 0 if the client is still there, -1 if it went away. */
static int drain_client(uint32_t id)
{
    for (;;) {
        client_t *c = client_find(id);
        if (!c)
            return -1;

        msg_t m;
        int rc = conn_next_msg(&c->conn, &m);
        if (rc == 0)
            return 0;
        if (rc < 0) {
            log_line("Client '%s' sent a malformed message, disconnecting.", c->user);
            clients_on_disconnect(c);
            return -1;
        }
        clients_on_message(c, &m);
        msg_free(&m);
    }
}

// Same as drain_client(), for workers.
static int drain_worker(uint32_t id)
{
    for (;;) {
        worker_t *w = live_worker(id);
        if (!w)
            return -1;

        msg_t m;
        int rc = conn_next_msg(&w->conn, &m);
        if (rc == 0)
            return 0;
        if (rc < 0) {
            log_line("Worker %u sent a malformed message, disconnecting.", w->id);
            workers_on_disconnect(w);
            return -1;
        }
        workers_on_message(w, &m);
        msg_free(&m);
    }
}

static void service_client(uint32_t id, short revents)
{
    client_t *c = client_find(id);
    if (!c)
        return;

    if ((revents & POLLOUT) && conn_flush(&c->conn) < 0) {
        clients_on_disconnect(c);
        return;
    }
    if (revents & (POLLIN | POLLHUP | POLLERR)) {
        int rc = conn_read(&c->conn);
        // Process whatever arrived before a close, then handle the close.
        if (drain_client(id) < 0)
            return;
        if (rc <= 0 && (c = client_find(id)) != NULL)
            clients_on_disconnect(c);
    }
}

static void service_worker(uint32_t id, short revents)
{
    worker_t *w = live_worker(id);
    if (!w)
        return;

    if ((revents & POLLOUT) && conn_flush(&w->conn) < 0) {
        workers_on_disconnect(w);
        return;
    }
    if (revents & (POLLIN | POLLHUP | POLLERR)) {
        int rc = conn_read(&w->conn);
        if (drain_worker(id) < 0)
            return;
        if (rc <= 0 && (w = live_worker(id)) != NULL)
            workers_on_disconnect(w);
    }
}

/* ------------------------- new connections ------------------------- */

static void drop_pending(int idx, const char *why)
{
    pending_t *p = &g_pending[idx];
    if (why)
        log_line("Closing connection from %s: %s.", p->ip, why);
    conn_close(&p->conn);
    p->used = 0;
}

static void accept_connections(void)
{
    for (;;) {
        int fd = accept(g_listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                log_line("accept() failed: %s", strerror(errno));
            return;
        }

        int idx = -1;
        for (int i = 0; i < MAX_PENDING; i++) {
            if (!g_pending[i].used) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            log_line("Too many connections that haven't identified themselves; rejecting one.");
            close(fd);
            continue;
        }

        // Linux doesn't pass O_NONBLOCK from the listening socket to accepted ones.
        net_set_nonblocking(fd);
        net_set_nodelay(fd);

        pending_t *p = &g_pending[idx];
        conn_init(&p->conn, fd);
        p->used = 1;
        p->since_ms = now_ms();
        if (net_peer_ip(fd, p->ip, sizeof p->ip) != 0)
            snprintf(p->ip, sizeof p->ip, "unknown");
    }
}

// Read the first message of a pending connection and hand it off.
static void service_pending(int idx)
{
    pending_t *p = &g_pending[idx];
    if (!p->used)
        return;

    int rc = conn_read(&p->conn);
    msg_t m;
    int got = conn_next_msg(&p->conn, &m);
    if (got == 0) {
        if (rc <= 0)
            drop_pending(idx, NULL);   // closed before saying anything
        return;
    }
    if (got < 0) {
        drop_pending(idx, "invalid message header");
        return;
    }

    // Ownership of the connection moves to clients.c or workers.c.
    conn_t conn = p->conn;
    char ip[64];
    snprintf(ip, sizeof ip, "%s", p->ip);
    p->used = 0;

    if (m.type == MSG_CLIENT_HELLO) {
        client_t *c = clients_add(&conn, &m);
        msg_free(&m);
        if (!c)
            return;
        uint32_t id = c->id;
        // Messages that arrived in the same read as the hello.
        if (drain_client(id) == 0 && rc <= 0 && (c = client_find(id)) != NULL)
            clients_on_disconnect(c);
    } else if (m.type == MSG_WORKER_REGISTER) {
        worker_t *w = workers_add(&conn, &m);
        msg_free(&m);
        if (!w)
            return;
        uint32_t id = w->id;
        if (drain_worker(id) == 0 && rc <= 0 && (w = live_worker(id)) != NULL)
            workers_on_disconnect(w);
    } else {
        log_line("Connection from %s sent %s before identifying itself; closing.",
                 ip, msg_type_name(m.type));
        msg_free(&m);
        conn_close(&conn);
    }
}

static void expire_pending(uint64_t now)
{
    for (int i = 0; i < MAX_PENDING; i++) {
        if (g_pending[i].used && now - g_pending[i].since_ms > PENDING_TIMEOUT_MS)
            drop_pending(i, "did not identify itself in time");
    }
}

static void service_discovery(void)
{
    char ip[64];
    if (discovery_responder_handle(g_discovery_fd, g_sched.tcp_port, ip, sizeof ip) == 1)
        log_line("Discovery request from %s, replied with TCP port %u.",
                 ip, (unsigned)g_sched.tcp_port);
}

/* ------------------------- the loop ------------------------- */

static void add_fd(nfds_t *n, int fd, short events, slot_kind_t kind, uint32_t ref)
{
    g_pfds[*n].fd = fd;
    g_pfds[*n].events = events;
    g_pfds[*n].revents = 0;
    g_slots[*n].kind = kind;
    g_slots[*n].ref = ref;
    (*n)++;
}

static short conn_events(const conn_t *c)
{
    return (short)(POLLIN | (conn_has_pending(c) ? POLLOUT : 0));
}

static nfds_t build_pollset(void)
{
    nfds_t n = 0;

    add_fd(&n, g_listen_fd, POLLIN, SLOT_LISTEN, 0);
    if (g_discovery_fd >= 0)
        add_fd(&n, g_discovery_fd, POLLIN, SLOT_DISCOVERY, 0);

    for (int i = 0; i < MAX_PENDING; i++) {
        if (g_pending[i].used)
            add_fd(&n, g_pending[i].conn.fd, POLLIN, SLOT_PENDING, (uint32_t)i);
    }
    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        worker_t *w = g_sched.workers[i];
        if (w && w->conn.fd >= 0)
            add_fd(&n, w->conn.fd, conn_events(&w->conn), SLOT_WORKER, w->id);
    }
    for (uint32_t i = 0; i < g_sched.n_clients; i++) {
        client_t *c = g_sched.clients[i];
        if (c && c->conn.fd >= 0)
            add_fd(&n, c->conn.fd, conn_events(&c->conn), SLOT_CLIENT, c->id);
    }
    return n;
}

static int open_sockets(void)
{
    g_listen_fd = net_listen_tcp(g_sched.tcp_port, LISTEN_BACKLOG);
    if (g_listen_fd < 0) {
        log_line("Cannot listen on TCP port %u: %s", (unsigned)g_sched.tcp_port, strerror(errno));
        return -1;
    }
    net_set_nonblocking(g_listen_fd);
    log_line("Started on port %u. Algorithm: %s", (unsigned)g_sched.tcp_port,
             sched_algo_name(g_sched.algo));

    g_discovery_fd = discovery_responder_open(g_sched.discovery_port);
    if (g_discovery_fd < 0) {
        // Not fatal: workers and clients can still use their fallback address.
        log_line("WARNING: Cannot bind UDP port %u for discovery (%s). "
                 "Workers and clients must use the fallback address.",
                 (unsigned)g_sched.discovery_port, strerror(errno));
    } else {
        net_set_nonblocking(g_discovery_fd);
        log_line("Discovery responder listening on UDP port %u.",
                 (unsigned)g_sched.discovery_port);
    }

    log_line("Listening for incoming connections...");
    return 0;
}

int server_run(void)
{
    if (open_sockets() != 0)
        return -1;

    uint64_t last_pass = now_ms();

    for (;;) {
        // Something asked for a scheduling pass: don't sleep in poll().
        int timeout = g_sched.pass_requested ? 0 : SERVER_POLL_MS;
        nfds_t n = build_pollset();

        int rc = poll(g_pfds, n, timeout);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            log_line("poll() failed: %s", strerror(errno));
            return -1;
        }

        for (nfds_t i = 0; i < n; i++) {
            short re = g_pfds[i].revents;
            if (re == 0)
                continue;
            switch (g_slots[i].kind) {
            case SLOT_LISTEN:    accept_connections(); break;
            case SLOT_DISCOVERY: service_discovery(); break;
            case SLOT_PENDING:   service_pending((int)g_slots[i].ref); break;
            case SLOT_WORKER:    service_worker(g_slots[i].ref, re); break;
            case SLOT_CLIENT:    service_client(g_slots[i].ref, re); break;
            }
        }

        uint64_t now = now_ms();
        expire_pending(now);
        workers_tick(now);
        cron_tick(now);

        if (g_sched.pass_requested || now - last_pass >= SCHEDULE_TICK_MS) {
            g_sched.pass_requested = 0;
            sched_pass();
            last_pass = now;
        }
    }
}
