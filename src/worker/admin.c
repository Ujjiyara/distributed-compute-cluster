/*
 * admin.c - Local admin commands and graceful draining (Section 9).
 *
 * The worker reads commands from stdin. `drain` (or Ctrl+C, which main.c
 * handles the same way) tells the scheduler to stop sending jobs, lets
 * the running ones finish and send their output, then disconnects and
 * exits. There is deliberately no client command for this: any client
 * could otherwise pull every worker out of the cluster.
 */
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "util.h"
#include "worker.h"

#define DRAIN_SETTLE_MS         500    // let an ASSIGN_JOB already on its way arrive
#define DRAIN_FLUSH_TIMEOUT_MS  5000   // max wait for the last messages to go out

void admin_init(void)
{
    g_worker.stdin_open = 1;
    log_line("Type 'drain' (or press Ctrl+C) to finish running jobs and leave the cluster.");
}

static void run_command(char *line)
{
    char *s = line;
    while (isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';

    if (*s == '\0')
        return;
    if (strcmp(s, "drain") == 0)
        drain_start(NULL);
    else if (strcmp(s, "help") == 0)
        log_line("Commands: drain (finish running jobs, then exit), help.");
    else
        log_line("Unknown command '%s'. Commands: drain, help.", s);
}

void admin_read_stdin(void)
{
    static char line[256];
    static size_t len;
    char buf[256];

    ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
    if (n < 0 && errno == EINTR)
        return;
    if (n <= 0) {
        // End of input (e.g. stdin is /dev/null), or EIO when started in
        // the background. Not a drain: just stop watching stdin.
        g_worker.stdin_open = 0;
        return;
    }

    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            line[len] = '\0';
            run_command(line);
            len = 0;
        } else if (len < sizeof line - 1) {
            line[len++] = buf[i];
        }
    }
}

void drain_start(const char *how)
{
    uint32_t n = jobs_count();

    if (g_worker.draining) {
        log_line("Already draining (%u active job%s).", n, n == 1 ? "" : "s");
        return;
    }
    g_worker.draining = 1;
    g_worker.drain_since_ms = now_ms();

    if (how)
        log_line("Draining initiated locally (%s).", how);
    else
        log_line("Draining initiated locally.");
    log_line("ALIVE -> DRAINING (no new jobs; %u active job%s will finish first).", n,
             n == 1 ? "" : "s");

    // Heartbeats carry the draining flag too, in case this notice is lost.
    if (g_worker.conn.fd >= 0) {
        wbuf_t b;
        wbuf_init(&b);
        link_send(MSG_DRAIN_NOTICE, &b);
        wbuf_free(&b);
    }
}

void drain_tick(uint64_t now)
{
    if (!g_worker.draining || jobs_count() > 0 || now < g_worker.drain_since_ms + DRAIN_SETTLE_MS)
        return;

    // Every job has finished and its JOB_FINISHED is queued: send it all, then leave.
    log_line("Drain complete (0 active jobs). Exiting gracefully.");
    if (link_flush(DRAIN_FLUSH_TIMEOUT_MS) != 0)
        log_line("Could not deliver everything to the scheduler before leaving.");
    link_close();
    exit(0);
}
