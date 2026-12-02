/*
 * protocol.h - The wire protocol shared by scheduler, worker and client.
 *
 * Every TCP message is a 12-byte header followed by a payload:
 *
 *     u32 magic   PROTO_MAGIC ("OSNC")
 *     u8  version PROTO_VERSION
 *     u8  reserved (0)
 *     u16 type    one of msg_type_t
 *     u32 length  payload bytes that follow (<= PROTO_MAX_PAYLOAD)
 *
 * Payloads are built with wire.h (big-endian integers, length-prefixed
 * strings). Each message type below has a struct plus a matching
 * msg_encode_<name>() / msg_decode_<name>() pair. See docs/PROTOCOL.md for
 * which side sends what, and in which order.
 *
 * Fields marked "zero-copy" point into msg_t.payload after decoding. They
 * stay valid only until that msg_t is freed.
 */
#ifndef OSN_PROTOCOL_H
#define OSN_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "states.h"
#include "wire.h"

#define PROTO_MAGIC        0x4F534E43u          // "OSNC"
#define PROTO_VERSION      1
#define PROTO_HEADER_SIZE  12
#define PROTO_MAX_PAYLOAD  (64u * 1024u * 1024u) // fits a big binary

typedef enum {
    // client -> scheduler
    MSG_CLIENT_HELLO = 100,   // msg_client_hello_t, always the first message
    MSG_SUBMIT,               // msg_submit_t
    MSG_STATUS_REQ,           // msg_id_req_t (job id)
    MSG_NODES_REQ,            // empty
    MSG_LOGS_REQ,             // msg_logs_req_t
    MSG_LOGS_UNFOLLOW,        // msg_id_req_t (job id), sent on Ctrl+C in -f
    MSG_CANCEL_REQ,           // msg_id_req_t (job id)
    MSG_MIGRATE_REQ,          // msg_id_req_t (job id)
    MSG_CRONS_REQ,            // empty
    MSG_CANCEL_CRON_REQ,      // msg_id_req_t (template id)

    // scheduler -> client
    MSG_CLIENT_HELLO_ACK = 200, // msg_client_hello_ack_t
    MSG_SUBMIT_RESP,            // msg_submit_resp_t
    MSG_REPLY,                  // msg_reply_t: text answer to status/nodes/...
    MSG_EVENT,                  // msg_event_t: async "[Event] ..." line
    MSG_LOG_DATA,               // msg_job_data_t: chunk of job output
    MSG_LOG_END,                // msg_log_end_t: end of a logs stream

    // worker -> scheduler
    MSG_WORKER_REGISTER = 300,  // msg_worker_register_t, first message
    MSG_HEARTBEAT,              // msg_heartbeat_t, every HEARTBEAT_INTERVAL_MS
    MSG_JOB_STARTED,            // msg_job_started_t
    MSG_JOB_OUTPUT,             // msg_job_data_t: new bytes of output.log
    MSG_JOB_FINISHED,           // msg_job_finished_t, after the last output
    MSG_DRAIN_NOTICE,           // empty: worker entered DRAINING
    MSG_CHECKPOINT,             // msg_checkpoint_t: job wrote a new state
    MSG_CACHE_INVENTORY,        // msg_cache_inventory_t: full list of hashes
    MSG_CACHE_MISS,             // msg_cache_miss_t: BIN_CACHED but file gone

    // scheduler -> worker
    MSG_REGISTER_ACK = 400,     // msg_register_ack_t
    MSG_ASSIGN_JOB,             // msg_assign_job_t
    MSG_CHECKPOINT_RESTORE,     // msg_checkpoint_t, sent before ASSIGN_JOB
    MSG_KILL_JOB                // msg_kill_job_t
} msg_type_t;

// A received message. Free the payload with msg_free().
typedef struct {
    uint16_t type;
    uint32_t len;
    uint8_t *payload;
} msg_t;

void        msg_free(msg_t *m);
const char *msg_type_name(uint16_t type);

// One entry of -depends-on: a job id, or "g<id>" for a whole group.
typedef struct {
    uint8_t  is_group;
    uint32_t id;
} dep_ref_t;

// ======================= client -> scheduler =======================

typedef struct {
    char username[USERNAME_MAX + 1];
} msg_client_hello_t;

typedef struct {
    char      binary[MAX_PATH_LEN]; // path or bare PATH command, e.g. "ls"
    uint32_t  cores;
    uint32_t  ram_mb;
    uint32_t  time_sec;
    uint32_t  gpu;                  // default 0
    uint8_t   prio;                 // 1 (highest) .. 3
    uint8_t   preemptible;          // -preemptible
    uint32_t  group_id;             // -group, 0 = none
    uint32_t  every_sec;            // -every, 0 = normal job
    uint32_t  n_deps;
    dep_ref_t deps[MAX_DEPS];       // -depends-on, unresolved
} msg_submit_t;

// STATUS_REQ, CANCEL_REQ, MIGRATE_REQ, LOGS_UNFOLLOW, CANCEL_CRON_REQ
typedef struct {
    uint32_t id;
} msg_id_req_t;

typedef struct {
    uint32_t job_id;
    uint8_t  follow;                // 1 for `logs <id> -f`
} msg_logs_req_t;

// ======================= scheduler -> client =======================

typedef struct {
    uint8_t ok;
    char    message[MAX_TEXT_LEN];
} msg_client_hello_ack_t;

typedef struct {
    uint8_t  status;                // submit_status_t
    uint32_t job_id;                // 0 when not created
    uint32_t template_id;           // set for SUBMIT_CRON_REGISTERED
    uint8_t  state;                 // job_state_t: QUEUED or WAITING
    char     message[MAX_TEXT_LEN]; // human-readable detail
} msg_submit_resp_t;

/* Generic text answer. The scheduler formats status/nodes/crons/cancel/
 * migrate output and the client prints it as-is. */
typedef struct {
    uint16_t    req_type;           // msg_type_t of the request answered
    int32_t     code;               // 0 = ok, otherwise an error
    const char *text;               // zero-copy, NOT NUL-terminated
    uint32_t    text_len;
} msg_reply_t;

typedef struct {
    uint32_t job_id;                // 0 for non-job events (worker warnings)
    char     text[MAX_TEXT_LEN];    // client prints "[Event] <text>"
} msg_event_t;

// LOG_DATA (scheduler -> client) and JOB_OUTPUT (worker -> scheduler)
typedef struct {
    uint32_t       job_id;
    const uint8_t *data;            // zero-copy
    uint32_t       data_len;
} msg_job_data_t;

typedef struct {
    uint32_t job_id;
    uint8_t  reason;                // log_end_reason_t
    uint8_t  state;                 // job_state_t at the time
} msg_log_end_t;

// ======================= worker -> scheduler =======================

typedef struct {
    uint32_t cores;                 // already clamped to the real machine
    uint32_t ram_mb;
    uint32_t gpu;
    char     hostname[MAX_NAME_LEN];
} msg_worker_register_t;

typedef struct {
    uint32_t job_id;
    uint64_t rss_kb;                // current resident memory
    uint64_t peak_rss_kb;
    uint64_t page_faults;           // major + minor
    uint64_t cpu_ms;                // user + system CPU time
} job_telemetry_t;

typedef struct {
    uint8_t         cpu_load;       // 0..100, loadavg / cores * 100
    uint8_t         draining;
    uint32_t        n_jobs;         // entries used in jobs[]
    job_telemetry_t jobs[MAX_JOBS_PER_WORKER];
} msg_heartbeat_t;

typedef struct {
    uint32_t job_id;
    int32_t  pid;
} msg_job_started_t;

typedef struct {
    uint32_t job_id;
    uint8_t  outcome;               // job_outcome_t
    int32_t  exit_code;             // valid if exited normally, else -1
    int32_t  term_signal;           // signal number if killed, else 0
    uint64_t peak_rss_kb;
    uint64_t cpu_ms;
    char     reason[MAX_TEXT_LEN];  // crash diagnosis, e.g. "Wall-clock ..."
} msg_job_finished_t;

// CHECKPOINT (worker -> scheduler) and CHECKPOINT_RESTORE (other way)
typedef struct {
    uint32_t       job_id;
    uint32_t       seq;             // checkpoint number, starts at 1
    const uint8_t *data;            // zero-copy
    uint32_t       data_len;
} msg_checkpoint_t;

/* hashes is heap-allocated by the decoder: release with
 * msg_cache_inventory_free(). When encoding, point it at your own array. */
typedef struct {
    uint32_t n;
    char   (*hashes)[HASH_HEX_LEN + 1];
} msg_cache_inventory_t;

typedef struct {
    uint32_t job_id;
    char     hash[HASH_HEX_LEN + 1];
} msg_cache_miss_t;

// ======================= scheduler -> worker =======================

typedef struct {
    uint32_t worker_id;
} msg_register_ack_t;

typedef struct {
    uint32_t       job_id;
    uint32_t       attempt;         // 1-based
    uint32_t       cores;
    uint32_t       ram_mb;
    uint32_t       time_sec;
    uint32_t       gpu;
    uint8_t        prio;
    uint8_t        bin_mode;        // bin_mode_t
    char           name[MAX_NAME_LEN];     // PATH: command; else file name
    char           hash[HASH_HEX_LEN + 1]; // FILE/CACHED, "" for PATH
    const uint8_t *data;            // BIN_FILE only, zero-copy
    uint32_t       data_len;
} msg_assign_job_t;

typedef struct {
    uint32_t job_id;
    uint8_t  reason;                // kill_reason_t
} msg_kill_job_t;

/* ===================== encode / decode functions =====================
 *
 * encode: appends the payload (not the header) to a wbuf. Check b->err,
 *         or let conn_send_wbuf()/net_send_wbuf() do it.
 * decode: 0 on success, -1 if the payload is malformed or has the wrong
 *         size. The caller checks m->type first.
 */
#define OSN_MSG_CODEC(name, type)                                   \
    void msg_encode_##name(wbuf_t *b, const type *v);               \
    int  msg_decode_##name(const msg_t *m, type *out);

OSN_MSG_CODEC(client_hello, msg_client_hello_t)
OSN_MSG_CODEC(submit, msg_submit_t)
OSN_MSG_CODEC(id_req, msg_id_req_t)
OSN_MSG_CODEC(logs_req, msg_logs_req_t)
OSN_MSG_CODEC(client_hello_ack, msg_client_hello_ack_t)
OSN_MSG_CODEC(submit_resp, msg_submit_resp_t)
OSN_MSG_CODEC(reply, msg_reply_t)
OSN_MSG_CODEC(event, msg_event_t)
OSN_MSG_CODEC(job_data, msg_job_data_t)
OSN_MSG_CODEC(log_end, msg_log_end_t)
OSN_MSG_CODEC(worker_register, msg_worker_register_t)
OSN_MSG_CODEC(heartbeat, msg_heartbeat_t)
OSN_MSG_CODEC(job_started, msg_job_started_t)
OSN_MSG_CODEC(job_finished, msg_job_finished_t)
OSN_MSG_CODEC(checkpoint, msg_checkpoint_t)
OSN_MSG_CODEC(cache_inventory, msg_cache_inventory_t)
OSN_MSG_CODEC(cache_miss, msg_cache_miss_t)
OSN_MSG_CODEC(register_ack, msg_register_ack_t)
OSN_MSG_CODEC(assign_job, msg_assign_job_t)
OSN_MSG_CODEC(kill_job, msg_kill_job_t)

#undef OSN_MSG_CODEC

void msg_cache_inventory_free(msg_cache_inventory_t *v);

#endif // OSN_PROTOCOL_H
