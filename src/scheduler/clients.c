// clients.c - Client table, login, requests and the per-job output buffer.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sched.h"
#include "util.h"

struct job_log {
    uint8_t *data;
    size_t   len;
    size_t   cap;
};

static void copy_str(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

client_t *client_find(uint32_t id) {
    for (uint32_t i = 0; i < g_sched.n_clients; i++) {
        client_t *c = g_sched.clients[i];
        if (c != NULL && c->id == id) return c;
    }
    return NULL;
}

int client_send(client_t *c, uint16_t type, const wbuf_t *payload) {
    if(c == NULL || c->conn.fd < 0) return -1;

    if (conn_send_wbuf(&c->conn, type, payload) != 0) {
        log_line("Client '%s' send failed.", c->user);
        return -1;
    }

    return 0;
}


client_t *clients_add(conn_t *conn, const msg_t *hello) {
    msg_client_hello_t h;

    if (msg_decode_client_hello(hello, &h) != 0) {
        log_line("Client sent a malformed hello; closing.");
        conn_close(conn);
        return NULL;
    }

    if (!username_valid(h.username)) {
        log_line("Client sent an invalid username; closing.");
        conn_close(conn);
        return NULL;
    }

    uint32_t slot = g_sched.n_clients;

    for (uint32_t i = 0; i < g_sched.n_clients; i++) {
        if (g_sched.clients[i] == NULL) {
            slot = i;
            break;
        }
    }

    if (slot == g_sched.n_clients) {
        if (g_sched.n_clients >= MAX_CLIENTS) {
            log_line("Too many clients; closing new connection.");
            conn_close(conn);
            return NULL;
        }
        g_sched.n_clients++;
    }

    client_t *c = calloc(1, sizeof *c);
    if (c == NULL) {
        conn_close(conn);
        return NULL;
    }

    c->id = g_sched.next_client_id++;
    c->conn = *conn;
    copy_str(c->user, sizeof c->user, h.username);

    if (net_peer_ip(c->conn.fd, c->ip, sizeof c->ip) != 0)
        copy_str(c->ip, sizeof c->ip, "unknown");

    g_sched.clients[slot] = c;

    msg_client_hello_ack_t ack;
    memset(&ack, 0, sizeof ack);
    ack.ok = 1;
    snprintf(ack.message, sizeof ack.message, "Logged in as %s.", c->user);

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_client_hello_ack(&b, &ack);
    client_send(c, MSG_CLIENT_HELLO_ACK, &b);
    wbuf_free(&b);

    log_line("Client '%s' connected from %s.", c->user, c->ip);

    return c;
}


void clients_on_disconnect(client_t *c) {
    if (c == NULL) return;

    log_line("Client '%s' disconnected.", c->user);
    conn_close(&c->conn);

    for (uint32_t i = 0; i < g_sched.n_clients; i++) {
        if (g_sched.clients[i] == c) {
            g_sched.clients[i] = NULL;
            break;
        }
    }

    free(c);
}


void clients_event(const job_t *job, const char *fmt, ...) {
    if (job == NULL || fmt == NULL) return;

    msg_event_t e;
    memset(&e, 0, sizeof e);
    e.job_id = job->id;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e.text, sizeof e.text, fmt, ap);
    va_end(ap);

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_event(&b, &e);

    client_t *c = client_find(job->owner_client_id);

    if (c != NULL) {
        client_send(c, MSG_EVENT, &b);
    } else {
        // the owner may have reconnected under a new client id
        for (uint32_t i = 0; i < g_sched.n_clients; i++) {
            c = g_sched.clients[i];
            if (c != NULL && strcmp(c->user, job->user) == 0)
                client_send(c, MSG_EVENT, &b);
        }
    }

    wbuf_free(&b);
}


void clients_event_user(const char *user, uint32_t job_id, const char *fmt, ...) {
    if (user == NULL || fmt == NULL) return;

    msg_event_t e;
    memset(&e, 0, sizeof e);
    e.job_id = job_id;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e.text, sizeof e.text, fmt, ap);
    va_end(ap);

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_event(&b, &e);

    for (uint32_t i = 0; i < g_sched.n_clients; i++) {
        client_t *c = g_sched.clients[i];
        if (c != NULL && strcmp(c->user, user) == 0)
            client_send(c, MSG_EVENT, &b);
    }

    wbuf_free(&b);
}


void clients_job_output(job_t *job, const uint8_t *data, uint32_t len) {
    if (job == NULL || data == NULL || len == 0) return;

    if (job->log == NULL) {
        job->log = calloc(1, sizeof *job->log);
        if (job->log != NULL) {
            job->log->cap = LOG_BUFFER_BYTES;
            job->log->data = malloc(job->log->cap);
            if (job->log->data == NULL) {
                free(job->log);
                job->log = NULL;
            }
        }
    }

    if (job->log != NULL) {
        if ((size_t)len >= job->log->cap) {
            memcpy(job->log->data, data + (len - job->log->cap),
                   job->log->cap);
            job->log->len = job->log->cap;
        } else {
            if (job->log->len + (size_t)len > job->log->cap) {
                size_t drop = job->log->len + (size_t)len - job->log->cap;
                memmove(job->log->data, job->log->data + drop,
                        job->log->len - drop);
                job->log->len -= drop;
            }
            memcpy(job->log->data + job->log->len, data, len);
            job->log->len += len;
        }
    }

    msg_job_data_t d = { .job_id = job->id, .data = data, .data_len = len };
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_job_data(&b, &d);

    for (uint32_t i = 0; i < g_sched.n_clients; i++) {
        client_t *c = g_sched.clients[i];
        if (c != NULL && c->follow_job == job->id)
            client_send(c, MSG_LOG_DATA, &b);
    }

    wbuf_free(&b);
}


void clients_job_ended(job_t *job) {
    if (job == NULL) return;

    msg_log_end_t e;
    memset(&e, 0, sizeof e);
    e.job_id = job->id;
    e.reason = LOGEND_FINISHED;
    e.state = (uint8_t)job->state;

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_log_end(&b, &e);

    for (uint32_t i = 0; i < g_sched.n_clients; i++) {
        client_t *c = g_sched.clients[i];
        if (c != NULL && c->follow_job == job->id) {
            client_send(c, MSG_LOG_END, &b);
            c->follow_job = 0;
        }
    }

    wbuf_free(&b);
}


static void send_reply(client_t *c, uint16_t req_type, int32_t code,
                       wbuf_t *text) {
    msg_reply_t r;
    r.req_type = req_type;
    r.code = code;
    r.text = (text != NULL && text->data != NULL) ? (const char *)text->data : "";
    r.text_len = (text != NULL) ? (uint32_t)text->len : 0;

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_reply(&b, &r);
    client_send(c, MSG_REPLY, &b);
    wbuf_free(&b);
}

static void reply_error(client_t *c, uint16_t req_type, const char *msg) {
    wbuf_t b;
    wbuf_init(&b);
    wbuf_printf(&b, "%s\n", msg);
    send_reply(c, req_type, -1, &b);
    wbuf_free(&b);
}

static void send_submit_resp(client_t *c, const msg_submit_resp_t *r) {
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_submit_resp(&b, r);
    client_send(c, MSG_SUBMIT_RESP, &b);
    wbuf_free(&b);
}

static void send_log_end(client_t *c, uint32_t job_id, uint8_t reason,
                         job_state_t state) {
    msg_log_end_t e;
    memset(&e, 0, sizeof e);
    e.job_id = job_id;
    e.reason = reason;
    e.state = (uint8_t)state;

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_log_end(&b, &e);
    client_send(c, MSG_LOG_END, &b);
    wbuf_free(&b);
}

static void send_log_snapshot(client_t *c, job_t *job) {
    if (job->log == NULL || job->log->len == 0) return;

    msg_job_data_t d = {
        .job_id = job->id,
        .data = job->log->data,
        .data_len = (uint32_t)job->log->len,
    };

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_job_data(&b, &d);
    client_send(c, MSG_LOG_DATA, &b);
    wbuf_free(&b);
}


static void format_status(job_t *job, wbuf_t *out) {
    wbuf_printf(out, "Job %u [%s]\n", job->id, job_state_name(job->state));
    wbuf_printf(out, "- User: %s\n", job->user);

    if (job->worker_id != 0)
        wbuf_printf(out, "- Assigned to: Worker %u\n", job->worker_id);
    else
        wbuf_printf(out, "- Assigned to: none\n");

    wbuf_printf(out, "- Cores: %u, RAM: %u MB, GPU: %u, Priority: %u\n",
                job->cores, job->ram_mb, job->gpu, (unsigned)job->prio);
    wbuf_printf(out, "- Attempt: %u\n", job->attempt);

    // a running job shows its current RAM; one that has run shows its peak (5D)
    if (job->state == JOB_RUNNING)
        wbuf_printf(out, "- Current RAM: %llu MB / %u MB Limit\n",
                    (unsigned long long)(job->telem.rss_kb / 1024), job->ram_mb);
    else if (job->started_ms != 0)
        wbuf_printf(out, "- Peak RAM: %llu MB / %u MB Limit\n",
                    (unsigned long long)(job->telem.peak_rss_kb / 1024), job->ram_mb);

    if (job->started_ms != 0) {
        wbuf_printf(out, "- Page Faults: %llu\n",
                    (unsigned long long)job->telem.page_faults);
        wbuf_printf(out, "- CPU Time: %.1f s\n",
                    (double)job->telem.cpu_ms / 1000.0);
    }

    checkpoint_describe(job, out);
}

static void format_nodes(wbuf_t *out) {
    int any = 0;

    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        worker_t *w = g_sched.workers[i];
        if (w == NULL) continue;

        any = 1;

        wbuf_printf(out, "Worker %u [%s]\n", w->id,
                    worker_state_name(w->state));
        wbuf_printf(out, "- Cores: %u/%u free, RAM: %u/%u MB free, GPU: %u/%u free\n",
                    w->cores_free, w->cores_total,
                    w->ram_free_mb, w->ram_total_mb,
                    w->gpu_free, w->gpu_total);
        wbuf_printf(out, "- Running jobs: %u\n", w->n_running);
        wbuf_printf(out, "- CPU load: %u%%\n", (unsigned)w->cpu_load);
    }

    if (!any) wbuf_printf(out, "No workers connected.\n");
}


void clients_on_message(client_t *c, const msg_t *m) {
    if (c == NULL || m == NULL) return;

    // the server calls this for every incoming frame
    switch (m->type) {
    case MSG_SUBMIT: {
        msg_submit_t req;

        if (msg_decode_submit(m, &req) != 0) {
            msg_submit_resp_t resp;
            memset(&resp, 0, sizeof resp);
            resp.status = SUBMIT_BAD_REQUEST;
            snprintf(resp.message, sizeof resp.message,
                     "Malformed submit request.");
            send_submit_resp(c, &resp);
            return;
        }

        msg_submit_resp_t resp;
        memset(&resp, 0, sizeof resp);

        if (req.every_sec > 0) {
            char err[MAX_TEXT_LEN] = "";
            uint32_t tid = cron_register(&req, c->user, c->id, err, sizeof err);

            if (tid == 0) {
                resp.status = SUBMIT_BAD_REQUEST;
                snprintf(resp.message, sizeof resp.message, "%s",
                         err[0] ? err : "Cannot register cron job.");
            } else {
                resp.status = SUBMIT_CRON_REGISTERED;
                resp.template_id = tid;
                snprintf(resp.message, sizeof resp.message,
                         "Cron template %u registered.", tid);
            }
        } else {
            // jobs.c and cron.c already log the submission, with its details
            (void)jobs_submit(&req, c->user, c->id, 0, 0, &resp);
        }

        send_submit_resp(c, &resp);
        break;
    }

    case MSG_STATUS_REQ: {
        msg_id_req_t r;

        if (msg_decode_id_req(m, &r) != 0) {
            reply_error(c, m->type, "Malformed request.");
            break;
        }

        job_t *job = job_find(r.id);
        if (job == NULL) {
            reply_error(c, m->type, "No such job.");
            break;
        }

        wbuf_t out;
        wbuf_init(&out);
        format_status(job, &out);
        send_reply(c, m->type, 0, &out);
        wbuf_free(&out);
        break;
    }

    case MSG_NODES_REQ: {
        wbuf_t out;
        wbuf_init(&out);
        format_nodes(&out);
        send_reply(c, m->type, 0, &out);
        wbuf_free(&out);
        break;
    }

    case MSG_LOGS_REQ: {
        msg_logs_req_t r;

        if (msg_decode_logs_req(m, &r) != 0) {
            reply_error(c, m->type, "Malformed request.");
            break;
        }

        job_t *job = job_find(r.job_id);
        if (job == NULL) {
            // LOG_END NO_SUCH_JOB is the answer; the client prints it once
            send_log_end(c, r.job_id, LOGEND_NO_SUCH_JOB, JOB_WAITING);
            break;
        }

        if (r.follow) {
            c->follow_job = job->id;
            log_line("Client '%s' following Job %u logs.", c->user, job->id);
        }

        send_log_snapshot(c, job);

        if (!r.follow) {
            // a plain logs request is a snapshot, even after the job ended
            send_log_end(c, job->id, LOGEND_SNAPSHOT, job->state);
        } else if (job_state_is_terminal(job->state)) {
            // a follow of a job that already ended: send the footer and stop
            c->follow_job = 0;
            send_log_end(c, job->id, LOGEND_FINISHED, job->state);
        }
        break;
    }

    case MSG_LOGS_UNFOLLOW:
        c->follow_job = 0;
        break;

    case MSG_CANCEL_REQ: {
        msg_id_req_t r;

        if (msg_decode_id_req(m, &r) != 0) {
            reply_error(c, m->type, "Malformed request.");
            break;
        }

        job_t *job = job_find(r.id);
        if (job == NULL) {
            reply_error(c, m->type, "No such job.");
            break;
        }

        wbuf_t out;
        wbuf_init(&out);
        int rc = jobs_cancel(job, c->user, &out);
        send_reply(c, m->type, rc == 0 ? 0 : -1, &out);
        wbuf_free(&out);
        break;
    }

    case MSG_MIGRATE_REQ: {
        msg_id_req_t r;

        if (msg_decode_id_req(m, &r) != 0) {
            reply_error(c, m->type, "Malformed request.");
            break;
        }

        job_t *job = job_find(r.id);
        if (job == NULL) {
            reply_error(c, m->type, "No such job.");
            break;
        }

        wbuf_t out;
        wbuf_init(&out);
        int rc = checkpoint_migrate(job, c->user, &out);
        send_reply(c, m->type, rc == 0 ? 0 : -1, &out);
        wbuf_free(&out);
        break;
    }

    case MSG_CRONS_REQ: {
        wbuf_t out;
        wbuf_init(&out);
        cron_list(&out);
        send_reply(c, m->type, 0, &out);
        wbuf_free(&out);
        break;
    }

    case MSG_CANCEL_CRON_REQ: {
        msg_id_req_t r;

        if (msg_decode_id_req(m, &r) != 0) {
            reply_error(c, m->type, "Malformed request.");
            break;
        }

        wbuf_t out;
        wbuf_init(&out);
        int rc = cron_cancel(r.id, c->user, &out);
        send_reply(c, m->type, rc == 0 ? 0 : -1, &out);
        wbuf_free(&out);
        break;
    }

    default:
        log_line("Client '%s' sent unhandled %s.", c->user,
                 msg_type_name(m->type));
        reply_error(c, m->type, "Unsupported request.");
        break;
    }
}
