/*
 * stubs.c - TEMPORARY. Delete before submitting.
 *
 * Weak placeholders so the scheduler links before every file exists.
 * A real definition in any other .c file replaces its placeholder.
 */
#include <stdio.h>
#include <stdlib.h>

#include "sched.h"

#define STUB __attribute__((weak))

// ---- jobs.c ----
STUB job_t *job_find(uint32_t id) { (void)id; return NULL; }

STUB job_t *jobs_submit(const msg_submit_t *req, const char *user, uint32_t owner_client_id,
                        uint32_t cron_id, uint32_t cron_run, msg_submit_resp_t *resp)
{
    (void)req; (void)user; (void)owner_client_id; (void)cron_id; (void)cron_run;
    resp->status = SUBMIT_BAD_REQUEST;
    resp->job_id = 0;
    snprintf(resp->message, sizeof resp->message, "Job submission is not implemented yet.");
    return NULL;
}

STUB void job_set_state(job_t *job, job_state_t to, const char *why) { (void)why; job->state = to; }
STUB void jobs_detach(job_t *job) { job->worker_id = 0; }
STUB void jobs_requeue(job_t *job, const char *why) { (void)why; job->state = JOB_QUEUED; }
STUB uint32_t jobs_queue_len(void) { return 0; }

STUB int jobs_cancel(job_t *job, const char *by_user, wbuf_t *reply)
{
    (void)job; (void)by_user;
    wbuf_printf(reply, "cancel is not implemented yet.");
    return -1;
}

STUB void jobs_on_started(worker_t *w, const msg_job_started_t *m) { (void)w; (void)m; }
STUB void jobs_on_finished(worker_t *w, const msg_job_finished_t *m) { (void)w; (void)m; }

// ---- deps.c ----
STUB int deps_resolve(job_t *job, const msg_submit_t *req, char *err, size_t errcap)
{
    (void)job;
    if (req->n_deps == 0)
        return 0;
    snprintf(err, errcap, "-depends-on is not implemented yet.");
    return -1;
}

STUB int deps_satisfied(const job_t *job) { (void)job; return 1; }
STUB void deps_on_job_terminal(job_t *job) { (void)job; }

// ---- policy.c ----
STUB void sched_request_pass(void) { g_sched.pass_requested = 1; }
STUB void sched_pass(void) {}
STUB int sched_start_job(job_t *job, worker_t *w) { (void)job; (void)w; return -1; }
STUB uint8_t sched_effective_prio(const job_t *job, uint64_t now) { (void)now; return job->prio; }

// ---- clients.c ----
STUB client_t *clients_add(conn_t *conn, const msg_t *hello)
{
    (void)hello;
    log_line("Client connected, but client support is not implemented yet; closing.");
    conn_close(conn);
    return NULL;
}

STUB void clients_on_message(client_t *c, const msg_t *m) { (void)c; (void)m; }
STUB void clients_on_disconnect(client_t *c) { conn_close(&c->conn); }
STUB client_t *client_find(uint32_t id) { (void)id; return NULL; }
STUB int client_send(client_t *c, uint16_t type, const wbuf_t *p) { (void)c; (void)type; (void)p; return -1; }
STUB void clients_event(const job_t *job, const char *fmt, ...) { (void)job; (void)fmt; }
STUB void clients_event_user(const char *user, uint32_t job_id, const char *fmt, ...)
{
    (void)user; (void)job_id; (void)fmt;
}
STUB void clients_job_output(job_t *job, const uint8_t *d, uint32_t n) { (void)job; (void)d; (void)n; }
STUB void clients_job_ended(job_t *job) { (void)job; }

// ---- workers.c ----
STUB worker_t *workers_add(conn_t *conn, const msg_t *reg)
{
    (void)reg;
    log_line("Worker connected, but worker support is not implemented yet; closing.");
    conn_close(conn);
    return NULL;
}

STUB void workers_on_message(worker_t *w, const msg_t *m) { (void)w; (void)m; }
STUB void workers_on_disconnect(worker_t *w) { conn_close(&w->conn); }
STUB worker_t *worker_find(uint32_t id) { (void)id; return NULL; }
STUB int worker_send(worker_t *w, uint16_t type, const wbuf_t *p) { (void)w; (void)type; (void)p; return -1; }
STUB void workers_tick(uint64_t now) { (void)now; }
STUB int worker_is_eligible(const worker_t *w) { (void)w; return 0; }
STUB int worker_fits(const worker_t *w, const job_t *job) { (void)w; (void)job; return 0; }
STUB void worker_reserve(worker_t *w, job_t *job) { (void)w; (void)job; }
STUB void worker_release(worker_t *w, job_t *job) { (void)w; (void)job; }
STUB int worker_kill_job(worker_t *w, job_t *job, kill_reason_t why, const char *by)
{
    (void)w; (void)job; (void)why; (void)by;
    return -1;
}
STUB void workers_rescue_jobs(worker_t *w) { (void)w; }

// ---- binaries.c ----
STUB void binaries_prepare_job(job_t *job) { job->bin_mode = BIN_PATH; job->bin_hash[0] = '\0'; }
STUB int binaries_worker_has(const worker_t *w, const job_t *job) { (void)w; (void)job; return 0; }
STUB int binaries_send_assign(job_t *job, worker_t *w) { (void)job; (void)w; return -1; }
STUB void binaries_on_inventory(worker_t *w, const msg_cache_inventory_t *m) { (void)w; (void)m; }
STUB void binaries_on_cache_miss(worker_t *w, const msg_cache_miss_t *m) { (void)w; (void)m; }
STUB void binaries_worker_free(worker_t *w) { (void)w; }

// ---- checkpoint.c ----
STUB void checkpoint_store(job_t *job, const msg_checkpoint_t *m) { (void)job; (void)m; }
STUB int checkpoint_send_restore(job_t *job, worker_t *w) { (void)job; (void)w; return 0; }
STUB void checkpoint_describe(const job_t *job, wbuf_t *out) { (void)job; (void)out; }
STUB int checkpoint_migrate(job_t *job, const char *by_user, wbuf_t *reply)
{
    (void)job; (void)by_user;
    wbuf_printf(reply, "migrate is not implemented yet.");
    return -1;
}

// ---- cron.c ----
STUB uint32_t cron_register(const msg_submit_t *req, const char *user, uint32_t owner_client_id,
                            char *err, size_t errcap)
{
    (void)req; (void)user; (void)owner_client_id;
    snprintf(err, errcap, "-every is not implemented yet.");
    return 0;
}

STUB void cron_tick(uint64_t now) { (void)now; }
STUB void cron_list(wbuf_t *out) { wbuf_printf(out, "crons is not implemented yet.\n"); }
STUB int cron_cancel(uint32_t id, const char *by_user, wbuf_t *reply)
{
    (void)id; (void)by_user;
    wbuf_printf(reply, "cancel-cron is not implemented yet.");
    return -1;
}
