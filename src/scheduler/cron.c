/*
 * cron.c - Recurring (cron) jobs (Section 12).
 *
 * `submit ... -every N` doesn't create a job: it registers a template
 * with its own id (1, 2, ...). The first copy goes into the normal job
 * queue at once, then one every N seconds, even if the previous copy is
 * still running. Each copy is an ordinary job with a new id but the same
 * command, resources and user. `cancel-cron` stops future copies only.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sched.h"
#include "util.h"

typedef struct {
    uint32_t     id;
    char         user[USERNAME_MAX + 1];
    uint32_t     owner_client_id;
    msg_submit_t req;              // what every copy is submitted with (every_sec = 0)
    uint32_t     every_sec;
    uint32_t     runs;             // copies injected so far
    uint64_t     next_due_ms;
    int          cancelled;
    int          blocked;          // last injection was refused (logged once)
} cron_t;

static cron_t  **g_crons;          // g_crons[i] has id i + 1; never freed
static uint32_t  g_n_crons;
static uint32_t  g_cap_crons;

static cron_t *cron_find(uint32_t id)
{
    return (id >= 1 && id <= g_n_crons) ? g_crons[id - 1] : NULL;
}

// The binary and flags, e.g. "./healthcheck.sh -cores 1 -ram 50 -time 10 -prio 2".
static void describe_command(const cron_t *c, char *buf, size_t cap)
{
    const msg_submit_t *r = &c->req;
    int n = snprintf(buf, cap, "%s -cores %u -ram %u -time %u -prio %u", r->binary, r->cores,
                     r->ram_mb, r->time_sec, (unsigned)r->prio);
    if (n > 0 && (size_t)n < cap && r->gpu)
        n += snprintf(buf + n, cap - (size_t)n, " -gpu %u", r->gpu);
    if (n > 0 && (size_t)n < cap && r->group_id)
        n += snprintf(buf + n, cap - (size_t)n, " -group %u", r->group_id);
    if (n > 0 && (size_t)n < cap && r->preemptible)
        snprintf(buf + n, cap - (size_t)n, " -preemptible");
}

/* Submit the next copy. 1 if a job was created; 0 if it was refused (e.g.
 * QUEUE_FULL), in which case it is tried again on the next tick. */
static int inject(cron_t *c)
{
    msg_submit_resp_t resp;
    job_t *job = jobs_submit(&c->req, c->user, c->owner_client_id, c->id, c->runs + 1, &resp);
    if (!job) {
        if (!c->blocked) {
            log_line("Cron %u could not inject run #%u: %s", c->id, c->runs + 1, resp.message);
            clients_event_user(c->user, 0, "Cron %u could not inject a job: %s", c->id,
                               resp.message);
            c->blocked = 1;
        }
        return 0;
    }

    c->blocked = 0;
    c->runs++;
    log_line("Cron %u injected Job %u (run #%u) for %s.", c->id, job->id, c->runs, c->user);
    clients_event(job, "Cron %u injected Job %u (run #%u).", c->id, job->id, c->runs);
    return 1;
}

uint32_t cron_register(const msg_submit_t *req, const char *user, uint32_t owner_client_id,
                       char *err, size_t errcap)
{
    if (req->every_sec == 0) {
        snprintf(err, errcap, "-every must be at least 1 second.");
        return 0;
    }
    if (req->n_deps > 0) {
        snprintf(err, errcap, "-every can't be combined with -depends-on.");
        return 0;
    }
    if (g_n_crons == g_cap_crons) {
        uint32_t cap = g_cap_crons ? g_cap_crons * 2 : 16;
        cron_t **p = realloc(g_crons, cap * sizeof *p);
        if (!p) {
            snprintf(err, errcap, "Scheduler is out of memory.");
            return 0;
        }
        g_crons = p;
        g_cap_crons = cap;
    }
    cron_t *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, errcap, "Scheduler is out of memory.");
        return 0;
    }

    c->id = g_n_crons + 1;   // template ids have their own numbering, from 1
    snprintf(c->user, sizeof c->user, "%s", user);
    c->owner_client_id = owner_client_id;
    c->req = *req;
    c->req.every_sec = 0;    // each copy is a normal job
    c->every_sec = req->every_sec;

    // The first copy goes in immediately. A request no job could be made
    // from is refused; a full queue isn't the template's fault, so the
    // copy is just retried on the next tick.
    uint64_t now = now_ms();
    msg_submit_resp_t resp;
    job_t *job = jobs_submit(&c->req, user, owner_client_id, c->id, 1, &resp);
    if (!job && resp.status != SUBMIT_QUEUE_FULL) {
        snprintf(err, errcap, "%s", resp.message);
        free(c);
        return 0;
    }
    g_crons[g_n_crons++] = c;

    char cmd[MAX_TEXT_LEN];
    describe_command(c, cmd, sizeof cmd);
    log_line("Cron %u registered by %s: every %u s: %s", c->id, user, c->every_sec, cmd);

    if (job) {
        c->runs = 1;
        c->next_due_ms = now + (uint64_t)c->every_sec * 1000;
        log_line("Cron %u injected Job %u (run #1) for %s.", c->id, job->id, user);
        clients_event(job, "Cron %u injected Job %u (run #1).", c->id, job->id);
    } else {
        c->next_due_ms = now;
        c->blocked = 1;
        log_line("Cron %u could not inject run #1: %s", c->id, resp.message);
    }
    return c->id;
}

void cron_tick(uint64_t now)
{
    for (uint32_t i = 0; i < g_n_crons; i++) {
        cron_t *c = g_crons[i];
        if (c->cancelled || now < c->next_due_ms)
            continue;
        if (!inject(c))
            continue;   // still due: retried on the next tick

        // Keep a fixed cadence; if we fell a whole interval behind, restart it.
        c->next_due_ms += (uint64_t)c->every_sec * 1000;
        if (c->next_due_ms <= now)
            c->next_due_ms = now + (uint64_t)c->every_sec * 1000;
    }
}

void cron_list(wbuf_t *out)
{
    if (g_n_crons == 0) {
        wbuf_printf(out, "No cron templates.\n");
        return;
    }

    wbuf_printf(out, "--- Cron Templates ---\n");
    wbuf_printf(out, "%-4s %-8s %-6s %-12s %-10s %s\n", "ID", "Every", "Runs", "User", "Status",
                "Command");
    for (uint32_t i = 0; i < g_n_crons; i++) {
        const cron_t *c = g_crons[i];
        char every[16], cmd[MAX_TEXT_LEN];
        snprintf(every, sizeof every, "%us", c->every_sec);
        describe_command(c, cmd, sizeof cmd);
        wbuf_printf(out, "%-4u %-8s %-6u %-12s %-10s %s\n", c->id, every, c->runs, c->user,
                    c->cancelled ? "cancelled" : "active", cmd);
    }
    wbuf_printf(out, "----------------------\n");
}

int cron_cancel(uint32_t template_id, const char *by_user, wbuf_t *reply)
{
    cron_t *c = cron_find(template_id);
    if (!c) {
        wbuf_printf(reply, "No cron template %u.", template_id);
        return -1;
    }
    if (c->cancelled) {
        wbuf_printf(reply, "Cron template %u is already cancelled.", template_id);
        return -1;
    }

    c->cancelled = 1;
    log_line("Cron %u cancelled by %s after %u run%s; its queued and running jobs are left alone.",
             c->id, by_user, c->runs, c->runs == 1 ? "" : "s");
    wbuf_printf(reply, "Cron template %u cancelled after %u run%s. Jobs it already started are "
                       "left alone.", c->id, c->runs, c->runs == 1 ? "" : "s");
    return 0;
}
