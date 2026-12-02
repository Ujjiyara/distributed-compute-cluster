/*
 * jobs.c - The job table and every job state change.
 *
 * Jobs live in g_sched.jobs[id] and are never freed, so `status` and
 * `logs` keep working after a job ends. All state changes go through
 * job_set_state(), which logs them and triggers the follow-up work.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sched.h"
#include "util.h"

job_t *job_find(uint32_t id)
{
    if (id == 0 || id > g_sched.n_jobs)
        return NULL;
    return g_sched.jobs[id];
}

static int jobs_reserve_slot(void)
{
    // Index 0 is unused, so the table needs n_jobs + 2 slots for one more job.
    uint32_t need = g_sched.n_jobs + 2;
    if (need <= g_sched.jobs_cap)
        return 0;

    uint32_t cap = g_sched.jobs_cap ? g_sched.jobs_cap * 2 : 256;
    while (cap < need)
        cap *= 2;
    job_t **p = realloc(g_sched.jobs, cap * sizeof *p);
    if (!p)
        return -1;
    memset(p + g_sched.jobs_cap, 0, (cap - g_sched.jobs_cap) * sizeof *p);
    g_sched.jobs = p;
    g_sched.jobs_cap = cap;
    return 0;
}

uint32_t jobs_queue_len(void)
{
    uint32_t n = 0;
    for (uint32_t id = 1; id <= g_sched.n_jobs; id++) {
        job_state_t s = g_sched.jobs[id]->state;
        if (s == JOB_QUEUED || s == JOB_WAITING)
            n++;
    }
    return n;
}

// 1 if a dependency has already ended in a way that can never satisfy it.
static int deps_any_failed(const job_t *job)
{
    for (uint32_t i = 0; i < job->n_dep_ids; i++) {
        const job_t *d = job_find(job->dep_ids[i]);
        if (d && (d->state == JOB_FAILED || d->state == JOB_FAILED_PERMANENT ||
                  d->state == JOB_CANCELLED))
            return 1;
    }
    return 0;
}

static void describe_waiting(const job_t *job, char *buf, size_t cap)
{
    size_t off = (size_t)snprintf(buf, cap, "WAITING on Job%s ", job->n_dep_ids > 1 ? "s" : "");
    for (uint32_t i = 0; i < job->n_dep_ids && off < cap; i++)
        off += (size_t)snprintf(buf + off, cap - off, "%s%u", i ? ", " : "", job->dep_ids[i]);
}

static const char *validate_request(const msg_submit_t *req)
{
    if (req->binary[0] == '\0')
        return "Missing program to run.";
    if (req->cores == 0)
        return "-cores must be at least 1.";
    if (req->ram_mb == 0)
        return "-ram must be at least 1 MB.";
    if (req->time_sec == 0)
        return "-time must be at least 1 second.";
    if (req->prio < PRIO_HIGHEST || req->prio > PRIO_LOWEST)
        return "-prio must be 1, 2 or 3.";
    if (req->every_sec != 0)
        return "-every jobs must be registered as cron templates.";
    return NULL;
}

job_t *jobs_submit(const msg_submit_t *req, const char *user, uint32_t owner_client_id,
                   uint32_t cron_id, uint32_t cron_run, msg_submit_resp_t *resp)
{
    memset(resp, 0, sizeof *resp);
    resp->state = JOB_QUEUED;

    const char *bad = validate_request(req);
    if (bad) {
        resp->status = SUBMIT_BAD_REQUEST;
        snprintf(resp->message, sizeof resp->message, "%s", bad);
        return NULL;
    }
    // Never block and never drop silently: refuse with QUEUE_FULL.
    if (jobs_queue_len() >= JOB_QUEUE_CAPACITY) {
        resp->status = SUBMIT_QUEUE_FULL;
        snprintf(resp->message, sizeof resp->message,
                 "Queue is full (%d jobs). Try again later.", JOB_QUEUE_CAPACITY);
        log_line("Rejected submit by %s: queue full.", user);
        return NULL;
    }

    job_t *job = calloc(1, sizeof *job);
    if (!job || jobs_reserve_slot() != 0) {
        free(job);
        resp->status = SUBMIT_BAD_REQUEST;
        snprintf(resp->message, sizeof resp->message, "Scheduler is out of memory.");
        return NULL;
    }

    snprintf(job->user, sizeof job->user, "%s", user);
    job->owner_client_id = owner_client_id;
    job->cron_id = cron_id;
    job->cron_run = cron_run;
    snprintf(job->binary, sizeof job->binary, "%s", req->binary);
    job->cores = req->cores;
    job->ram_mb = req->ram_mb;
    job->time_sec = req->time_sec;
    job->gpu = req->gpu;
    job->prio = req->prio;
    job->preemptible = req->preemptible;
    job->group_id = req->group_id;
    job->attempt = 1;
    job->exit_code = -1;

    // Resolve before taking an id, so a rejected job doesn't use one up.
    char err[MAX_TEXT_LEN];
    if (deps_resolve(job, req, err, sizeof err) != 0) {
        free(job->dep_ids);
        free(job);
        resp->status = SUBMIT_BAD_DEPENDENCY;
        snprintf(resp->message, sizeof resp->message, "%s", err);
        return NULL;
    }

    job->id = ++g_sched.n_jobs;
    g_sched.jobs[job->id] = job;
    job->submit_ms = now_ms();
    binaries_prepare_job(job);

    if (job->n_dep_ids > 0 && !deps_satisfied(job))
        job->state = JOB_WAITING;
    else
        job->state = JOB_QUEUED;
    job->queued_since_ms = job->submit_ms;

    log_line("Job %u SUBMITTED by %s: %s, %u cores, %u MB, %u s, prio %u%s%s -> %s",
             job->id, user, job->binary, job->cores, job->ram_mb, job->time_sec,
             job->prio, job->gpu ? ", GPU" : "", job->preemptible ? ", preemptible" : "",
             job_state_name(job->state));

    resp->status = SUBMIT_OK;
    resp->job_id = job->id;
    resp->state = (uint8_t)job->state;
    if (job->state == JOB_WAITING)
        describe_waiting(job, resp->message, sizeof resp->message);

    // A dependency already failed or was cancelled: this job can never run.
    if (job->state == JOB_WAITING && deps_any_failed(job)) {
        job_set_state(job, JOB_CANCELLED, "a dependency already failed or was cancelled");
        resp->state = JOB_CANCELLED;
        snprintf(resp->message, sizeof resp->message,
                 "CANCELLED: a dependency already failed or was cancelled");
    }

    if (job->state == JOB_QUEUED)
        sched_request_pass();
    return job;
}

// Drop preemption holds that were waiting for this job to start (Section 10).
static void release_holds_for(const job_t *job)
{
    int released = 0;
    for (uint32_t id = 1; id <= g_sched.n_jobs; id++) {
        job_t *j = g_sched.jobs[id];
        if (j->held_for_job == job->id) {
            j->held_for_job = 0;
            released = 1;
        }
    }
    if (released)
        sched_request_pass();
}

void job_set_state(job_t *job, job_state_t to, const char *why)
{
    job_state_t from = job->state;
    if (from == to)
        return;

    job->state = to;
    if (why && *why)
        log_line("Job %u %s -> %s (%s)", job->id, job_state_name(from), job_state_name(to), why);
    else
        log_line("Job %u %s -> %s", job->id, job_state_name(from), job_state_name(to));

    uint64_t now = now_ms();
    if (to == JOB_QUEUED) {
        job->queued_since_ms = now;
        sched_request_pass();
    }
    if (to == JOB_RUNNING)
        job->started_ms = now;

    // The priority 1 job either started or will never start.
    if (to == JOB_RUNNING || job_state_is_terminal(to))
        release_holds_for(job);

    if (job_state_is_terminal(to)) {
        job->finished_ms = now;
        deps_on_job_terminal(job);
        clients_job_ended(job);
    }
}

void jobs_detach(job_t *job)
{
    if (job->worker_id != 0) {
        worker_t *w = worker_find(job->worker_id);
        if (w)
            worker_release(w, job);
    }
    job->worker_id = 0;
    job->pid = 0;
    job->kill_pending = 0;
    job->kill_requested_by[0] = '\0';
}

void jobs_requeue(job_t *job, const char *why)
{
    jobs_detach(job);
    job_set_state(job, JOB_QUEUED, why);
}

int jobs_cancel(job_t *job, const char *by_user, wbuf_t *reply)
{
    if (!job) {
        wbuf_printf(reply, "No such job.");
        return -1;
    }
    if (job_state_is_terminal(job->state)) {
        wbuf_printf(reply, "Job %u has already finished (%s).", job->id, job_state_name(job->state));
        return -1;
    }

    job_state_t from = job->state;
    char why[96];

    // Tell the owner first: job_set_state() below cancels dependents, and
    // their events must come after this one.
    clients_event(job, "Job %u %s -> CANCELLED (requested by %s).",
                  job->id, job_state_name(from), by_user);

    if (from == JOB_RUNNING) {
        worker_t *w = worker_find(job->worker_id);
        int sent = (w && w->conn.fd >= 0) &&
                   worker_kill_job(w, job, KILL_CANCEL, by_user) == 0;
        if (sent) {
            // Resources stay booked until the worker confirms the process is gone.
            snprintf(why, sizeof why, "kill sent, requested by %s", by_user);
            job_set_state(job, JOB_CANCELLED, why);
            wbuf_printf(reply, "Job %u cancelled; kill sent to Worker %u.", job->id, w->id);
        } else {
            jobs_detach(job);
            snprintf(why, sizeof why, "requested by %s, worker unreachable", by_user);
            job_set_state(job, JOB_CANCELLED, why);
            wbuf_printf(reply, "Job %u cancelled (its worker is unreachable).", job->id);
        }
    } else {
        snprintf(why, sizeof why, "requested by %s", by_user);
        job_set_state(job, JOB_CANCELLED, why);
        wbuf_printf(reply, "Job %u cancelled.", job->id);
    }

    return 0;
}

// The job is running on w, and this message is about its current placement.
static job_t *job_on_worker(worker_t *w, uint32_t job_id, const char *what)
{
    job_t *job = job_find(job_id);
    if (!job || job->worker_id != w->id) {
        log_line("Ignoring %s for Job %u from Worker %u (not placed there).", what, job_id, w->id);
        return NULL;
    }
    return job;
}

void jobs_on_started(worker_t *w, const msg_job_started_t *m)
{
    job_t *job = job_on_worker(w, m->job_id, "JOB_STARTED");
    if (!job)
        return;
    job->pid = m->pid;
    log_line("Job %u started on Worker %u (pid %d).", job->id, w->id, (int)m->pid);
}

void jobs_on_finished(worker_t *w, const msg_job_finished_t *m)
{
    job_t *job = job_on_worker(w, m->job_id, "JOB_FINISHED");
    if (!job)
        return;

    uint8_t kill = job->kill_pending;
    job->exit_code = m->exit_code;
    job->term_signal = m->term_signal;
    snprintf(job->reason, sizeof job->reason, "%s", m->reason);
    if (m->peak_rss_kb > job->telem.peak_rss_kb)
        job->telem.peak_rss_kb = m->peak_rss_kb;
    if (m->cpu_ms > job->telem.cpu_ms)
        job->telem.cpu_ms = m->cpu_ms;
    job->telem.rss_kb = 0;

    jobs_detach(job);
    sched_request_pass();   // resources were freed

    // Cancelled while running: the state already changed when the kill was sent.
    if (job->state != JOB_RUNNING) {
        log_line("Job %u process on Worker %u has exited; resources released.", job->id, w->id);
        return;
    }

    // A job that finished on its own just before our kill landed still counts.
    if (m->outcome == OUTCOME_COMPLETED) {
        clients_event(job, "Job %u COMPLETED successfully.", job->id);
        job_set_state(job, JOB_COMPLETED, "exit code 0");
        return;
    }

    if (kill == KILL_PREEMPT || m->outcome == OUTCOME_PREEMPTED) {
        jobs_requeue(job, "preempted, attempt not counted");
        clients_event(job, "Job %u was preempted by a priority 1 job and moved back to QUEUED.",
                      job->id);
        return;
    }
    if (kill == KILL_MIGRATE || m->outcome == OUTCOME_MIGRATED) {
        char why[64];
        snprintf(why, sizeof why, "migrated off Worker %u", w->id);
        jobs_requeue(job, why);
        clients_event(job, "Job %u stopped on Worker %u and moved back to QUEUED; %s.",
                      job->id, w->id,
                      job->ckpt ? "it resumes from its latest checkpoint"
                                : "it has no checkpoint, so it restarts from the beginning");
        return;
    }
    if (kill == KILL_CANCEL || m->outcome == OUTCOME_CANCELLED) {
        job_set_state(job, JOB_CANCELLED, "killed on request");
        return;
    }

    const char *reason = job->reason[0] ? job->reason : "unknown failure";
    clients_event(job, "Job %u FAILED. Reason: %s.", job->id, reason);
    job_set_state(job, JOB_FAILED, reason);
}
