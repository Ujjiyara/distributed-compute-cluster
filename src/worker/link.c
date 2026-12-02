/*
 * link.c - The worker's connection to the scheduler (Sections 2B, 2C, 4C).
 *
 * Finding the scheduler, registering, heartbeats and dropping the
 * connection. Reconnecting is just link_connect() again: the scheduler
 * treats every registration as a new worker with a new id.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "discovery.h"
#include "log.h"
#include "util.h"
#include "worker.h"

// Discovery first; the command-line address only if every retry failed.
static int find_scheduler(char *ip, size_t cap, uint16_t *port)
{
    log_line("Looking for scheduler via UDP discovery (port %u)...",
             (unsigned)g_worker.discovery_port);

    if (discovery_find(g_worker.discovery_port, ip, cap, port) == 0) {
        log_line("Scheduler found at %s:%u.", ip, (unsigned)*port);
        return 0;
    }
    if (g_worker.have_fallback) {
        snprintf(ip, cap, "%s", g_worker.fallback_ip);
        *port = g_worker.fallback_port;
        log_line("No discovery reply, using fallback %s:%u.", ip, (unsigned)*port);
        return 0;
    }
    log_line("No discovery reply and no fallback address given.");
    return -1;
}

// Wait up to timeout_ms for fd to become readable. 1 ready, 0 timeout, -1 error.
static int wait_readable(int fd, int timeout_ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;

    for (;;) {
        uint64_t now = now_ms();
        int left = now >= deadline ? 0 : (int)(deadline - now);
        int rc = poll(&p, 1, left);
        if (rc >= 0)
            return rc > 0 ? 1 : 0;
        if (errno != EINTR)
            return -1;
    }
}

static int send_register(int fd)
{
    msg_worker_register_t reg;
    memset(&reg, 0, sizeof reg);
    reg.cores = g_worker.cores;
    reg.ram_mb = g_worker.ram_mb;
    reg.gpu = g_worker.gpu;
    if (gethostname(reg.hostname, sizeof reg.hostname) != 0)
        snprintf(reg.hostname, sizeof reg.hostname, "unknown");
    reg.hostname[sizeof reg.hostname - 1] = '\0';

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_worker_register(&b, &reg);
    int rc = net_send_wbuf(fd, MSG_WORKER_REGISTER, &b);
    wbuf_free(&b);
    return rc;
}

// The scheduler's answer to WORKER_REGISTER. 0 and *id filled in, or -1.
static int recv_register_ack(int fd, uint32_t *id)
{
    if (wait_readable(fd, REGISTER_TIMEOUT_MS) != 1) {
        log_line("No reply to registration within %d s.", REGISTER_TIMEOUT_MS / 1000);
        return -1;
    }

    msg_t m;
    if (net_recv_msg(fd, &m) != 1) {
        log_line("Scheduler closed the connection during registration.");
        return -1;
    }

    msg_register_ack_t ack;
    int ok = m.type == MSG_REGISTER_ACK && msg_decode_register_ack(&m, &ack) == 0;
    if (!ok)
        log_line("Expected REGISTER_ACK from the scheduler, got %s.", msg_type_name(m.type));
    msg_free(&m);

    if (!ok)
        return -1;
    *id = ack.worker_id;
    return 0;
}

int link_connect(void)
{
    // Before registration the worker logs without an id.
    g_worker.id = 0;
    log_set_tag("WORKER");

    char ip[64];
    uint16_t port;
    if (find_scheduler(ip, sizeof ip, &port) != 0)
        return -1;

    log_line("Connecting to scheduler at %s:%u...", ip, (unsigned)port);
    int fd = net_connect_tcp(ip, port);
    if (fd < 0) {
        log_line("Cannot connect to %s:%u.", ip, (unsigned)port);
        return -1;
    }

    uint32_t id;
    if (send_register(fd) != 0) {
        log_line("Cannot send registration to %s:%u.", ip, (unsigned)port);
        close(fd);
        return -1;
    }
    if (recv_register_ack(fd, &id) != 0) {
        close(fd);
        return -1;
    }

    // From here on the poll() loop owns the socket. Jobs must not inherit it.
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    net_set_nonblocking(fd);
    conn_init(&g_worker.conn, fd);
    g_worker.id = id;
    log_set_tag("WORKER %u", id);
    log_line("Registered successfully. ID: %u. Capacity: %u Cores, %u MB RAM, %u GPU.",
             id, g_worker.cores, g_worker.ram_mb, g_worker.gpu);

    // A new scheduler (or new id) knows nothing: tell it what's cached here.
    cache_send_inventory();

    // First heartbeat right away, then every HEARTBEAT_INTERVAL_MS.
    g_worker.next_heartbeat_ms = now_ms();
    log_line("Heartbeat active. Waiting for jobs...");
    return 0;
}

void link_close(void)
{
    if (g_worker.conn.fd >= 0)
        conn_close(&g_worker.conn);
    g_worker.id = 0;
}

void link_disconnect(const char *why)
{
    if (g_worker.conn.fd < 0)
        return;
    log_line("Lost connection to the scheduler (%s).", why ? why : "unknown reason");
    link_close();
}

int link_flush(int timeout_ms)
{
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;

    while (g_worker.conn.fd >= 0 && conn_has_pending(&g_worker.conn)) {
        uint64_t now = now_ms();
        if (now >= deadline)
            return -1;
        struct pollfd p = { .fd = g_worker.conn.fd, .events = POLLOUT };
        int rc = poll(&p, 1, (int)(deadline - now));
        if (rc < 0 && errno != EINTR)
            return -1;
        if (rc > 0 && conn_flush(&g_worker.conn) < 0)
            return -1;
    }
    return g_worker.conn.fd >= 0 ? 0 : -1;
}

int link_send(uint16_t type, const wbuf_t *payload)
{
    if (g_worker.conn.fd < 0)
        return -1;
    if (conn_send_wbuf(&g_worker.conn, type, payload) != 0) {
        link_disconnect("send failed");
        return -1;
    }
    return 0;
}

// 1-minute load average as a share of this machine's cores, 0..100.
static uint8_t cpu_load_percent(void)
{
    double avg;
    if (getloadavg(&avg, 1) != 1 || g_worker.online_cores < 1)
        return 0;

    double pct = avg / (double)g_worker.online_cores * 100.0;
    if (pct <= 0.0)
        return 0;
    if (pct >= 100.0)
        return 100;
    return (uint8_t)(pct + 0.5);
}

void link_heartbeat_tick(uint64_t now)
{
    if (g_worker.conn.fd < 0 || now < g_worker.next_heartbeat_ms)
        return;

    // Fixed cadence, so poll() wake-up delays don't add up to a drift.
    g_worker.next_heartbeat_ms += HEARTBEAT_INTERVAL_MS;
    if (g_worker.next_heartbeat_ms <= now)   // far behind (e.g. process was stopped)
        g_worker.next_heartbeat_ms = now + HEARTBEAT_INTERVAL_MS;

    static msg_heartbeat_t hb;   // static: jobs[] makes it a few KB
    memset(&hb, 0, sizeof hb);
    hb.cpu_load = cpu_load_percent();
    hb.draining = (uint8_t)g_worker.draining;

    // Every running job's latest telemetry (sampled by monitor.c).
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++) {
        if (g_jobs[i].used)
            hb.jobs[hb.n_jobs++] = g_jobs[i].telem;
    }

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_heartbeat(&b, &hb);
    link_send(MSG_HEARTBEAT, &b);
    wbuf_free(&b);
}
