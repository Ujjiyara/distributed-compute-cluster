// workers.c - Worker table, registration, heartbeats and placement accounting.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sched.h"
#include "util.h"

static void copy_str(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

worker_t *worker_find(uint32_t id) {
    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        worker_t *w = g_sched.workers[i];
        if (w != NULL && w->id == id) return w;
    }
    return NULL;
}


int worker_send(worker_t *w, uint16_t type, const wbuf_t *payload) {
    if (w == NULL || w->conn.fd < 0) return -1;

    if (conn_send_wbuf(&w->conn, type, payload) != 0) {
        log_line("Worker %u send failed.", w->id);
        return -1;
    }

    return 0;
}


worker_t *workers_add(conn_t *conn, const msg_t *reg) {
    msg_worker_register_t r;

    if (msg_decode_worker_register(reg, &r) != 0) {
        log_line("Worker sent a malformed register; closing.");
        conn_close(conn);
        return NULL;
    }

    uint32_t slot = g_sched.n_workers;

    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        if (g_sched.workers[i] == NULL) {
            slot = i;
            break;
        }
    }

    if (slot == g_sched.n_workers) {
        if (g_sched.n_workers >= MAX_WORKERS) {
            log_line("Too many workers; closing new connection.");
            conn_close(conn);
            return NULL;
        }
        g_sched.n_workers++;
    }

    worker_t *w = calloc(1, sizeof *w);
    if (w == NULL) {
        conn_close(conn);
        return NULL;
    }

    w->id = g_sched.next_worker_id++;
    w->conn = *conn;

    if (net_peer_ip(w->conn.fd, w->ip, sizeof w->ip) != 0)
        copy_str(w->ip, sizeof w->ip, "unknown");

    copy_str(w->hostname, sizeof w->hostname, r.hostname);

    w->cores_total = w->cores_free = r.cores;
    w->ram_total_mb = w->ram_free_mb = r.ram_mb;
    w->gpu_total = w->gpu_free = r.gpu;

    w->state = WORKER_ALIVE;
    w->last_heartbeat_ms = now_ms();

    g_sched.workers[slot] = w;

    msg_register_ack_t ack = { .worker_id = w->id };
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_register_ack(&b, &ack);
    worker_send(w, MSG_REGISTER_ACK, &b);
    wbuf_free(&b);

    log_line("Worker %u connected. Cores: %u, RAM: %u MB, GPU: %u",
             w->id, w->cores_total, w->ram_total_mb, w->gpu_total);

    // a worker became available: one of the triggers for a pass (4A)
    sched_request_pass();

    return w;
}


void workers_on_message(worker_t *w, const msg_t *m) {
    if (w == NULL || m == NULL) return;

    switch (m->type) {
    case MSG_HEARTBEAT: {
        msg_heartbeat_t hb;

        if (msg_decode_heartbeat(m, &hb) != 0) {
            log_line("Worker %u sent a malformed heartbeat.", w->id);
            break;
        }

        w->last_heartbeat_ms = now_ms();
        w->missed_heartbeats = 0;
        w->cpu_load = hb.cpu_load;

        if (w->state == WORKER_SUSPECTED) {
            w->state = WORKER_ALIVE;
            log_line("Worker %u -> ALIVE (heartbeat)", w->id);
        }

        // the worker may announce draining before the notice reaches us
        if (hb.draining && w->state != WORKER_DRAINING) {
            w->state = WORKER_DRAINING;
            log_line("Worker %u -> DRAINING", w->id);
        }

        for (uint32_t i = 0; i < hb.n_jobs && i < MAX_JOBS_PER_WORKER; i++) {
            job_t *job = job_find(hb.jobs[i].job_id);
            if (job != NULL && job->worker_id == w->id)
                job->telem = hb.jobs[i];
        }

        // a heartbeat is one of the triggers for a pass (4A)
        sched_request_pass();
        break;
    }

    case MSG_JOB_STARTED: {
        msg_job_started_t js;

        if (msg_decode_job_started(m, &js) != 0) {
            log_line("Worker %u sent a malformed job-started.", w->id);
            break;
        }

        jobs_on_started(w, &js);
        break;
    }

    case MSG_JOB_OUTPUT: {
        msg_job_data_t d;

        if (msg_decode_job_data(m, &d) != 0) {
            log_line("Worker %u sent malformed job output.", w->id);
            break;
        }

        job_t *job = job_find(d.job_id);
        if (job != NULL)
            clients_job_output(job, d.data, d.data_len);
        break;
    }

    case MSG_JOB_FINISHED: {
        msg_job_finished_t jf;

        if (msg_decode_job_finished(m, &jf) != 0) {
            log_line("Worker %u sent a malformed job-finished.", w->id);
            break;
        }

        jobs_on_finished(w, &jf);
        break;
    }

    case MSG_DRAIN_NOTICE:
        // stop handing this worker new work, but let it finish what it has
        if (w->state != WORKER_DRAINING) {
            w->state = WORKER_DRAINING;
            log_line("Worker %u -> DRAINING", w->id);
        }
        break;

    case MSG_CHECKPOINT: {
        msg_checkpoint_t ck;

        if (msg_decode_checkpoint(m, &ck) != 0) {
            log_line("Worker %u sent a malformed checkpoint.", w->id);
            break;
        }

        // only from the worker running it: a late one from its old worker
        // must not overwrite a newer checkpoint
        job_t *job = job_find(ck.job_id);
        if (job != NULL && job->worker_id == w->id)
            checkpoint_store(job, &ck);
        break;
    }

    case MSG_CACHE_INVENTORY: {
        msg_cache_inventory_t inv;

        if (msg_decode_cache_inventory(m, &inv) != 0) {
            log_line("Worker %u sent a malformed cache inventory.", w->id);
            break;
        }

        binaries_on_inventory(w, &inv);
        msg_cache_inventory_free(&inv);
        break;
    }

    case MSG_CACHE_MISS: {
        msg_cache_miss_t cm;

        if (msg_decode_cache_miss(m, &cm) != 0) {
            log_line("Worker %u sent a malformed cache miss.", w->id);
            break;
        }

        binaries_on_cache_miss(w, &cm);
        break;
    }

    default:
        log_line("Worker %u sent unhandled %s.", w->id, msg_type_name(m->type));
        break;
    }
}


void workers_tick(uint64_t now) {
    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        worker_t *w = g_sched.workers[i];

        if (w == NULL || w->conn.fd < 0) continue;
        if (w->state != WORKER_ALIVE && w->state != WORKER_SUSPECTED &&
            w->state != WORKER_DRAINING)
            continue;

        uint64_t elapsed = now > w->last_heartbeat_ms ? now - w->last_heartbeat_ms : 0;

        // a heartbeat counts as missed only once it is clearly late, so normal
        // jitter doesn't flap ALIVE <-> SUSPECTED (SUSPECTED ~2.5 s, DEAD ~6.5 s)
        uint64_t grace = HEARTBEAT_INTERVAL_MS / 4;
        uint32_t misses = elapsed > grace
                              ? (uint32_t)((elapsed - grace) / HEARTBEAT_INTERVAL_MS) : 0;

        w->missed_heartbeats = misses;

        // elapsed time instead of a counter: a late tick must not count twice
        if (misses >= DEAD_AFTER_MISSES) {
            w->state = WORKER_DEAD;
            log_line("Worker %u -> DEAD (%u missed heartbeats)", w->id, misses);
            workers_rescue_jobs(w);

            // a late worker must register again as a new worker, not linger
            // connected but DEAD (it notices the close and reconnects)
            conn_close(&w->conn);
            binaries_worker_free(w);
        } else if (misses >= SUSPECT_AFTER_MISSES && w->state == WORKER_ALIVE) {
            w->state = WORKER_SUSPECTED;
            log_line("Worker %u -> SUSPECTED (missed heartbeat)", w->id);

            for (uint32_t k = 0; k < w->n_running; k++) {
                job_t *job = job_find(w->running[k]);
                if (job != NULL)
                    clients_event(job, "WARNING: Worker %u SUSPECTED (missed heartbeat).", w->id);
            }
        }
    }
}

void workers_on_disconnect(worker_t *w) {
    if (w == NULL) return;

    conn_close(&w->conn);

    if (w->state == WORKER_DRAINING) {
        w->state = WORKER_DEAD;

        if (w->n_running == 0) {
            // drained workers finish their jobs, then leave on purpose
            log_line("Worker %u drained and disconnected.", w->id);
        } else {
            // it left with work still booked: that is a failure, not a drain
            log_line("Worker %u drained but disconnected with %u job%s still running.",
                     w->id, w->n_running, w->n_running == 1 ? "" : "s");
            workers_rescue_jobs(w);
        }
    } else if (w->state != WORKER_DEAD) {
        w->state = WORKER_DEAD;
        log_line("Worker %u -> DEAD (connection lost)", w->id);
        workers_rescue_jobs(w);
    }

    binaries_worker_free(w);
}

void workers_rescue_jobs(worker_t *w) {
    if (w == NULL) return;

    // worker_release() swaps the last job into slot i, so i stays put
    for (uint32_t i = 0; i < w->n_running; ) {
        job_t *job = job_find(w->running[i]);

        if (job == NULL) {
            w->running[i] = w->running[w->n_running - 1];
            w->n_running--;
            continue;
        }

        worker_release(w, job);
        job->worker_id = 0;
        job->pid = 0;

        // a cancel was already sent: keep it cancelled, don't run it again
        if (job->state == JOB_CANCELLED) {
            log_line("Job %u was already cancelled; Worker %u died before confirming.",
                     job->id, w->id);
            continue;
        }

        clients_event(job, "WARNING: Worker %u DEAD.", w->id);

        // RUNNING -> LOST, then QUEUED or FAILED_PERMANENT (the spec's state machine)
        job_set_state(job, JOB_LOST, "worker dead");

        if (job->attempt >= MAX_JOB_ATTEMPTS) {
            // before the state change, which cancels dependents and sends their events
            clients_event(job, "Job %u FAILED_PERMANENT after %u attempts.", job->id, job->attempt);
            job_set_state(job, JOB_FAILED_PERMANENT, "worker dead, no attempts left");
        } else {
            // the event names the attempt that was lost, as in the spec's 4C example
            uint32_t lost_attempt = job->attempt++;
            jobs_requeue(job, "worker dead");
            clients_event(job, "Job %u (attempt %u) moved back to QUEUED.", job->id, lost_attempt);
        }
    }
}

int worker_is_eligible(const worker_t *w) {
    return w != NULL && w->conn.fd >= 0 && w->state == WORKER_ALIVE;
}

int worker_fits(const worker_t *w, const job_t *job) {
    if (w == NULL || job == NULL) return 0;

    return w->n_running < MAX_JOBS_PER_WORKER &&
           w->cores_free >= job->cores &&
           w->ram_free_mb >= job->ram_mb &&
           w->gpu_free >= job->gpu;
}


void worker_reserve(worker_t *w, job_t *job) {
    if (w == NULL || job == NULL) return;

    if (w->n_running >= MAX_JOBS_PER_WORKER) {
        log_line("Worker %u running table is full.", w->id);
        return;
    }

    w->cores_free -= job->cores;
    w->ram_free_mb -= job->ram_mb;
    w->gpu_free -= job->gpu;

    w->running[w->n_running++] = job->id;
}

void worker_release(worker_t *w, job_t *job) {
    if (w == NULL || job == NULL) return;

    int found = -1;

    for (uint32_t i = 0; i < w->n_running; i++) {
        if (w->running[i] == job->id) {
            found = (int)i;
            break;
        }
    }

    // releasing twice would corrupt the free counters
    if (found < 0) return;

    w->running[found] = w->running[w->n_running - 1];
    w->n_running--;

    w->cores_free += job->cores;
    w->ram_free_mb += job->ram_mb;
    w->gpu_free += job->gpu;
}

int worker_kill_job(worker_t *w, job_t *job, kill_reason_t why, const char *by_user) {
    if (w == NULL || job == NULL) return -1;

    msg_kill_job_t k = { .job_id = job->id, .reason = (uint8_t)why };

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_kill_job(&b, &k);

    if (worker_send(w, MSG_KILL_JOB, &b) != 0) {
        wbuf_free(&b);
        return -1;
    }

    wbuf_free(&b);

    job->kill_pending = (uint8_t)why;
    copy_str(job->kill_requested_by, sizeof job->kill_requested_by,
             by_user != NULL ? by_user : "");

    log_line("Job %u kill (%s) sent to Worker %u (requested by %s).",
             job->id, kill_reason_name(why), w->id,
             by_user != NULL ? by_user : "unknown");

    return 0;
}
