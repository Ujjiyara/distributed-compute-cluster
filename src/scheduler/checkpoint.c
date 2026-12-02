// checkpoint.c - Keep each job's latest checkpoint and resume jobs from it.
#include <stdlib.h>
#include <string.h>

#include "sched.h"
#include "util.h"

// Latest checkpoint one job reported; replaced every time the job writes.
struct job_ckpt {
    uint32_t seq;
    uint8_t *data;
    uint32_t len;
    uint64_t stored_ms;
};

void checkpoint_store(job_t *job, const msg_checkpoint_t *m) {
    if (job == NULL || m == NULL)
        return;

    // the worker sends a few KB; anything big is a bug or an attack
    if (m->data_len > CHECKPOINT_MAX_BYTES) {
        log_line("Job %u: checkpoint #%u is %u bytes, over the %u-byte limit; dropped.",
                 job->id, m->seq, m->data_len, CHECKPOINT_MAX_BYTES);
        return;
    }

    if (job->ckpt == NULL) {
        job->ckpt = calloc(1, sizeof *job->ckpt);
        if (job->ckpt == NULL) {
            log_line("Job %u: out of memory for its checkpoint.", job->id);
            return;
        }
    }

    // the decoded bytes die with the message, so keep our own copy
    uint8_t *copy = NULL;

    if (m->data_len > 0) {
        copy = malloc(m->data_len);
        if (copy == NULL) {
            log_line("Job %u: out of memory for checkpoint #%u.", job->id, m->seq);
            return;
        }
        memcpy(copy, m->data, m->data_len);
    }

    free(job->ckpt->data);
    job->ckpt->data = copy;
    job->ckpt->len = m->data_len;
    job->ckpt->seq = m->seq;
    job->ckpt->stored_ms = now_ms();

    log_line("Job %u checkpoint #%u (%u bytes).", job->id, m->seq, m->data_len);
}

int checkpoint_send_restore(job_t *job, worker_t *w) {
    if (job == NULL || w == NULL)
        return -1;

    if (job->ckpt == NULL)
        return 0;

    msg_checkpoint_t c;
    memset(&c, 0, sizeof c);

    c.job_id = job->id;
    c.seq = job->ckpt->seq;
    c.data = job->ckpt->data;
    c.data_len = job->ckpt->len;

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_checkpoint(&b, &c);

    int rc = worker_send(w, MSG_CHECKPOINT_RESTORE, &b);

    wbuf_free(&b);

    if (rc != 0)
        return -1;

    log_line("Job %u: checkpoint #%u (%u bytes) sent to Worker %u.", job->id,
             c.seq, c.data_len, w->id);

    return 0;
}

void checkpoint_describe(const job_t *job, wbuf_t *out) {
    if (job == NULL || out == NULL || job->ckpt == NULL)
        return;

    uint64_t now = now_ms();
    uint64_t age_ms = now > job->ckpt->stored_ms ? now - job->ckpt->stored_ms : 0;

    wbuf_printf(out, "- Checkpoint: #%u, %u bytes, %llu s ago\n",
                job->ckpt->seq, job->ckpt->len,
                (unsigned long long)(age_ms / 1000));
}

int checkpoint_migrate(job_t *job, const char *by_user, wbuf_t *reply) {
    if (job == NULL) {
        wbuf_printf(reply, "No such job.");
        return -1;
    }

    if (job->state != JOB_RUNNING) {
        wbuf_printf(reply, "Job %u is not RUNNING.", job->id);
        return -1;
    }

    if (job->kill_pending != 0) {
        wbuf_printf(reply, "Job %u is already stopping.", job->id);
        return -1;
    }

    worker_t *w = worker_find(job->worker_id);

    if (w == NULL || w->conn.fd < 0) {
        wbuf_printf(reply, "Job %u has no reachable worker.", job->id);
        return -1;
    }

    // the next pass must not put the job back on this worker
    job->avoid_worker_id = job->worker_id;

    if (worker_kill_job(w, job, KILL_MIGRATE, by_user) != 0) {
        job->avoid_worker_id = 0;
        wbuf_printf(reply, "Could not reach Worker %u; Job %u stays where it is.",
                    w->id, job->id);
        return -1;
    }

    if (job->ckpt != NULL)
        wbuf_printf(reply, "Migrating Job %u off Worker %u. It will resume from checkpoint #%u.",
                    job->id, w->id, job->ckpt->seq);
    else
        wbuf_printf(reply, "Migrating Job %u off Worker %u. It will restart from the beginning.",
                    job->id, w->id);

    return 0;
}
