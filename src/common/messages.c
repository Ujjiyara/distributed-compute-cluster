/*
 * messages.c - Encoders and decoders for every protocol message.
 *
 * The field order in each encode function IS the wire format. Keep the
 * matching decode function in the same order when changing either one.
 */
#include "protocol.h"

#include <stdlib.h>
#include <string.h>

void msg_free(msg_t *m)
{
    if (!m)
        return;
    free(m->payload);
    m->payload = NULL;
    m->len = 0;
}

const char *msg_type_name(uint16_t type)
{
    switch ((msg_type_t)type) {
    case MSG_CLIENT_HELLO:       return "CLIENT_HELLO";
    case MSG_SUBMIT:             return "SUBMIT";
    case MSG_STATUS_REQ:         return "STATUS_REQ";
    case MSG_NODES_REQ:          return "NODES_REQ";
    case MSG_LOGS_REQ:           return "LOGS_REQ";
    case MSG_LOGS_UNFOLLOW:      return "LOGS_UNFOLLOW";
    case MSG_CANCEL_REQ:         return "CANCEL_REQ";
    case MSG_MIGRATE_REQ:        return "MIGRATE_REQ";
    case MSG_CRONS_REQ:          return "CRONS_REQ";
    case MSG_CANCEL_CRON_REQ:    return "CANCEL_CRON_REQ";
    case MSG_CLIENT_HELLO_ACK:   return "CLIENT_HELLO_ACK";
    case MSG_SUBMIT_RESP:        return "SUBMIT_RESP";
    case MSG_REPLY:              return "REPLY";
    case MSG_EVENT:              return "EVENT";
    case MSG_LOG_DATA:           return "LOG_DATA";
    case MSG_LOG_END:            return "LOG_END";
    case MSG_WORKER_REGISTER:    return "WORKER_REGISTER";
    case MSG_HEARTBEAT:          return "HEARTBEAT";
    case MSG_JOB_STARTED:        return "JOB_STARTED";
    case MSG_JOB_OUTPUT:         return "JOB_OUTPUT";
    case MSG_JOB_FINISHED:       return "JOB_FINISHED";
    case MSG_DRAIN_NOTICE:       return "DRAIN_NOTICE";
    case MSG_CHECKPOINT:         return "CHECKPOINT";
    case MSG_CACHE_INVENTORY:    return "CACHE_INVENTORY";
    case MSG_CACHE_MISS:         return "CACHE_MISS";
    case MSG_REGISTER_ACK:       return "REGISTER_ACK";
    case MSG_ASSIGN_JOB:         return "ASSIGN_JOB";
    case MSG_CHECKPOINT_RESTORE: return "CHECKPOINT_RESTORE";
    case MSG_KILL_JOB:           return "KILL_JOB";
    }
    return "UNKNOWN";
}

#define DECODE_BEGIN(m)                                 \
    rbuf_t r_;                                          \
    rbuf_t *r = &r_;                                    \
    rbuf_init(r, (m)->payload, (m)->len);               \
    memset(out, 0, sizeof *out)

#define DECODE_END() return rbuf_done(r) ? 0 : -1

// ---------------------------- client -> scheduler ----------------------------

void msg_encode_client_hello(wbuf_t *b, const msg_client_hello_t *v)
{
    wbuf_str(b, v->username);
}

int msg_decode_client_hello(const msg_t *m, msg_client_hello_t *out)
{
    DECODE_BEGIN(m);
    rbuf_str(r, out->username, sizeof out->username);
    DECODE_END();
}

void msg_encode_submit(wbuf_t *b, const msg_submit_t *v)
{
    wbuf_str(b, v->binary);
    wbuf_u32(b, v->cores);
    wbuf_u32(b, v->ram_mb);
    wbuf_u32(b, v->time_sec);
    wbuf_u32(b, v->gpu);
    wbuf_u8(b, v->prio);
    wbuf_u8(b, v->preemptible);
    wbuf_u32(b, v->group_id);
    wbuf_u32(b, v->every_sec);
    if (v->n_deps > MAX_DEPS) {
        b->err = 1;
        return;
    }
    wbuf_u32(b, v->n_deps);
    for (uint32_t i = 0; i < v->n_deps; i++) {
        wbuf_u8(b, v->deps[i].is_group);
        wbuf_u32(b, v->deps[i].id);
    }
}

int msg_decode_submit(const msg_t *m, msg_submit_t *out)
{
    DECODE_BEGIN(m);
    rbuf_str(r, out->binary, sizeof out->binary);
    out->cores = rbuf_u32(r);
    out->ram_mb = rbuf_u32(r);
    out->time_sec = rbuf_u32(r);
    out->gpu = rbuf_u32(r);
    out->prio = rbuf_u8(r);
    out->preemptible = rbuf_u8(r);
    out->group_id = rbuf_u32(r);
    out->every_sec = rbuf_u32(r);
    out->n_deps = rbuf_u32(r);
    if (out->n_deps > MAX_DEPS)
        return -1;
    for (uint32_t i = 0; i < out->n_deps; i++) {
        out->deps[i].is_group = rbuf_u8(r);
        out->deps[i].id = rbuf_u32(r);
    }
    DECODE_END();
}

void msg_encode_id_req(wbuf_t *b, const msg_id_req_t *v)
{
    wbuf_u32(b, v->id);
}

int msg_decode_id_req(const msg_t *m, msg_id_req_t *out)
{
    DECODE_BEGIN(m);
    out->id = rbuf_u32(r);
    DECODE_END();
}

void msg_encode_logs_req(wbuf_t *b, const msg_logs_req_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_u8(b, v->follow);
}

int msg_decode_logs_req(const msg_t *m, msg_logs_req_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->follow = rbuf_u8(r);
    DECODE_END();
}

// ---------------------------- scheduler -> client ----------------------------

void msg_encode_client_hello_ack(wbuf_t *b, const msg_client_hello_ack_t *v)
{
    wbuf_u8(b, v->ok);
    wbuf_str(b, v->message);
}

int msg_decode_client_hello_ack(const msg_t *m, msg_client_hello_ack_t *out)
{
    DECODE_BEGIN(m);
    out->ok = rbuf_u8(r);
    rbuf_str(r, out->message, sizeof out->message);
    DECODE_END();
}

void msg_encode_submit_resp(wbuf_t *b, const msg_submit_resp_t *v)
{
    wbuf_u8(b, v->status);
    wbuf_u32(b, v->job_id);
    wbuf_u32(b, v->template_id);
    wbuf_u8(b, v->state);
    wbuf_str(b, v->message);
}

int msg_decode_submit_resp(const msg_t *m, msg_submit_resp_t *out)
{
    DECODE_BEGIN(m);
    out->status = rbuf_u8(r);
    out->job_id = rbuf_u32(r);
    out->template_id = rbuf_u32(r);
    out->state = rbuf_u8(r);
    rbuf_str(r, out->message, sizeof out->message);
    DECODE_END();
}

void msg_encode_reply(wbuf_t *b, const msg_reply_t *v)
{
    wbuf_u16(b, v->req_type);
    wbuf_i32(b, v->code);
    wbuf_bytes(b, v->text, v->text ? v->text_len : 0);
}

int msg_decode_reply(const msg_t *m, msg_reply_t *out)
{
    DECODE_BEGIN(m);
    out->req_type = rbuf_u16(r);
    out->code = rbuf_i32(r);
    out->text = (const char *)rbuf_bytes(r, &out->text_len);
    DECODE_END();
}

void msg_encode_event(wbuf_t *b, const msg_event_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_str(b, v->text);
}

int msg_decode_event(const msg_t *m, msg_event_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    rbuf_str(r, out->text, sizeof out->text);
    DECODE_END();
}

void msg_encode_job_data(wbuf_t *b, const msg_job_data_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_bytes(b, v->data, v->data ? v->data_len : 0);
}

int msg_decode_job_data(const msg_t *m, msg_job_data_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->data = rbuf_bytes(r, &out->data_len);
    DECODE_END();
}

void msg_encode_log_end(wbuf_t *b, const msg_log_end_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_u8(b, v->reason);
    wbuf_u8(b, v->state);
}

int msg_decode_log_end(const msg_t *m, msg_log_end_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->reason = rbuf_u8(r);
    out->state = rbuf_u8(r);
    DECODE_END();
}

// ---------------------------- worker -> scheduler ----------------------------

void msg_encode_worker_register(wbuf_t *b, const msg_worker_register_t *v)
{
    wbuf_u32(b, v->cores);
    wbuf_u32(b, v->ram_mb);
    wbuf_u32(b, v->gpu);
    wbuf_str(b, v->hostname);
}

int msg_decode_worker_register(const msg_t *m, msg_worker_register_t *out)
{
    DECODE_BEGIN(m);
    out->cores = rbuf_u32(r);
    out->ram_mb = rbuf_u32(r);
    out->gpu = rbuf_u32(r);
    rbuf_str(r, out->hostname, sizeof out->hostname);
    DECODE_END();
}

void msg_encode_heartbeat(wbuf_t *b, const msg_heartbeat_t *v)
{
    wbuf_u8(b, v->cpu_load);
    wbuf_u8(b, v->draining);
    if (v->n_jobs > MAX_JOBS_PER_WORKER) {
        b->err = 1;
        return;
    }
    wbuf_u32(b, v->n_jobs);
    for (uint32_t i = 0; i < v->n_jobs; i++) {
        const job_telemetry_t *t = &v->jobs[i];
        wbuf_u32(b, t->job_id);
        wbuf_u64(b, t->rss_kb);
        wbuf_u64(b, t->peak_rss_kb);
        wbuf_u64(b, t->page_faults);
        wbuf_u64(b, t->cpu_ms);
    }
}

int msg_decode_heartbeat(const msg_t *m, msg_heartbeat_t *out)
{
    DECODE_BEGIN(m);
    out->cpu_load = rbuf_u8(r);
    out->draining = rbuf_u8(r);
    out->n_jobs = rbuf_u32(r);
    if (out->n_jobs > MAX_JOBS_PER_WORKER)
        return -1;
    for (uint32_t i = 0; i < out->n_jobs; i++) {
        job_telemetry_t *t = &out->jobs[i];
        t->job_id = rbuf_u32(r);
        t->rss_kb = rbuf_u64(r);
        t->peak_rss_kb = rbuf_u64(r);
        t->page_faults = rbuf_u64(r);
        t->cpu_ms = rbuf_u64(r);
    }
    DECODE_END();
}

void msg_encode_job_started(wbuf_t *b, const msg_job_started_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_i32(b, v->pid);
}

int msg_decode_job_started(const msg_t *m, msg_job_started_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->pid = rbuf_i32(r);
    DECODE_END();
}

void msg_encode_job_finished(wbuf_t *b, const msg_job_finished_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_u8(b, v->outcome);
    wbuf_i32(b, v->exit_code);
    wbuf_i32(b, v->term_signal);
    wbuf_u64(b, v->peak_rss_kb);
    wbuf_u64(b, v->cpu_ms);
    wbuf_str(b, v->reason);
}

int msg_decode_job_finished(const msg_t *m, msg_job_finished_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->outcome = rbuf_u8(r);
    out->exit_code = rbuf_i32(r);
    out->term_signal = rbuf_i32(r);
    out->peak_rss_kb = rbuf_u64(r);
    out->cpu_ms = rbuf_u64(r);
    rbuf_str(r, out->reason, sizeof out->reason);
    DECODE_END();
}

void msg_encode_checkpoint(wbuf_t *b, const msg_checkpoint_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_u32(b, v->seq);
    wbuf_bytes(b, v->data, v->data ? v->data_len : 0);
}

int msg_decode_checkpoint(const msg_t *m, msg_checkpoint_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->seq = rbuf_u32(r);
    out->data = rbuf_bytes(r, &out->data_len);
    DECODE_END();
}

void msg_encode_cache_inventory(wbuf_t *b, const msg_cache_inventory_t *v)
{
    wbuf_u32(b, v->n);
    for (uint32_t i = 0; i < v->n; i++)
        wbuf_str(b, v->hashes[i]);
}

int msg_decode_cache_inventory(const msg_t *m, msg_cache_inventory_t *out)
{
    DECODE_BEGIN(m);
    uint32_t n = rbuf_u32(r);
    // Each entry needs at least its 4-byte length, which bounds n.
    if (r->err || n > (r->len - r->pos) / 4)
        return -1;
    if (n > 0) {
        out->hashes = calloc(n, sizeof *out->hashes);
        if (!out->hashes)
            return -1;
    }
    out->n = n;
    for (uint32_t i = 0; i < n; i++)
        rbuf_str(r, out->hashes[i], sizeof out->hashes[i]);
    if (!rbuf_done(r)) {
        msg_cache_inventory_free(out);
        return -1;
    }
    return 0;
}

void msg_cache_inventory_free(msg_cache_inventory_t *v)
{
    free(v->hashes);
    v->hashes = NULL;
    v->n = 0;
}

void msg_encode_cache_miss(wbuf_t *b, const msg_cache_miss_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_str(b, v->hash);
}

int msg_decode_cache_miss(const msg_t *m, msg_cache_miss_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    rbuf_str(r, out->hash, sizeof out->hash);
    DECODE_END();
}

// ---------------------------- scheduler -> worker ----------------------------

void msg_encode_register_ack(wbuf_t *b, const msg_register_ack_t *v)
{
    wbuf_u32(b, v->worker_id);
}

int msg_decode_register_ack(const msg_t *m, msg_register_ack_t *out)
{
    DECODE_BEGIN(m);
    out->worker_id = rbuf_u32(r);
    DECODE_END();
}

void msg_encode_assign_job(wbuf_t *b, const msg_assign_job_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_u32(b, v->attempt);
    wbuf_u32(b, v->cores);
    wbuf_u32(b, v->ram_mb);
    wbuf_u32(b, v->time_sec);
    wbuf_u32(b, v->gpu);
    wbuf_u8(b, v->prio);
    wbuf_u8(b, v->bin_mode);
    wbuf_str(b, v->name);
    wbuf_str(b, v->hash);
    wbuf_bytes(b, v->data, v->data ? v->data_len : 0);
}

int msg_decode_assign_job(const msg_t *m, msg_assign_job_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->attempt = rbuf_u32(r);
    out->cores = rbuf_u32(r);
    out->ram_mb = rbuf_u32(r);
    out->time_sec = rbuf_u32(r);
    out->gpu = rbuf_u32(r);
    out->prio = rbuf_u8(r);
    out->bin_mode = rbuf_u8(r);
    rbuf_str(r, out->name, sizeof out->name);
    rbuf_str(r, out->hash, sizeof out->hash);
    out->data = rbuf_bytes(r, &out->data_len);
    DECODE_END();
}

void msg_encode_kill_job(wbuf_t *b, const msg_kill_job_t *v)
{
    wbuf_u32(b, v->job_id);
    wbuf_u8(b, v->reason);
}

int msg_decode_kill_job(const msg_t *m, msg_kill_job_t *out)
{
    DECODE_BEGIN(m);
    out->job_id = rbuf_u32(r);
    out->reason = rbuf_u8(r);
    DECODE_END();
}
