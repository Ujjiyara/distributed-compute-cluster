/*
 * sched.h - Shared data and functions used across the scheduler's files.
 *
 * The scheduler is one thread running one poll() loop (server.c), so
 * files call each other directly without locks. Handlers must never
 * block: no sleep(), no blocking reads, no waiting for a reply.
 *
 * Job flow: SUBMIT -> jobs_submit() -> QUEUED -> sched_pass() ->
 * sched_start_job() -> ASSIGN_JOB -> JOB_FINISHED -> jobs_on_finished()
 * -> job_set_state(). A DEAD worker's jobs go through workers_rescue_jobs().
 */
#ifndef OSN_SCHED_H
#define OSN_SCHED_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "log.h"
#include "net.h"
#include "protocol.h"
#include "states.h"
#include "wire.h"

#define FIRST_WORKER_ID   1001
#define MAX_WORKERS       256   // includes DEAD workers kept for `nodes`
#define MAX_CLIENTS       256
#define SERVER_POLL_MS    250   // longest poll() wait; *_tick() run at least this often

// Private per-file data, defined only inside the .c file that uses it.
struct job_log;        // clients.c: 64 KB output buffer for one job
struct job_ckpt;       // checkpoint.c: latest checkpoint for one job
struct worker_cache;   // binaries.c: hashes one worker has cached

// ---- Data ----

typedef struct job {
    // Set once by jobs_submit()
    uint32_t id;                         // also the submission order
    char     user[USERNAME_MAX + 1];
    uint32_t owner_client_id;            // connection that submitted it
    uint32_t cron_id;                    // template that spawned it, 0 if none
    uint32_t cron_run;                   // run number within that template

    char     binary[MAX_PATH_LEN];
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t time_sec;
    uint32_t gpu;
    uint8_t  prio;                       // as submitted, 1..3 (aging is computed)
    uint8_t  preemptible;
    uint32_t group_id;                   // 0 = none

    // Lifecycle: change state ONLY through job_set_state()
    job_state_t state;
    uint32_t attempt;                    // 1-based; +1 only when its worker dies
    uint64_t submit_ms;
    uint64_t queued_since_ms;            // last time it entered QUEUED (aging)
    uint64_t started_ms;
    uint64_t finished_ms;
    uint32_t worker_id;                  // worker it runs on, 0 if none
    int32_t  pid;                        // from JOB_STARTED, 0 if unknown

    // Resolved dependency job ids, groups already expanded
    uint32_t *dep_ids;
    uint32_t  n_dep_ids;

    uint32_t held_for_job;               // preempted for this job; 0 = no hold
    uint32_t avoid_worker_id;            // migrated off this worker; 0 = none

    // Kill bookkeeping: set when KILL_JOB is sent, read by jobs_on_finished()
    uint8_t  kill_pending;               // kill_reason_t, 0 = none
    char     kill_requested_by[USERNAME_MAX + 1];

    // Latest values from heartbeats
    job_telemetry_t telem;

    // From JOB_FINISHED
    int32_t  exit_code;
    int32_t  term_signal;
    char     reason[MAX_TEXT_LEN];

    // Filled by binaries_prepare_job()
    uint8_t  bin_mode;                   // bin_mode_t: BIN_PATH or BIN_FILE
    char     bin_hash[HASH_HEX_LEN + 1]; // "" for BIN_PATH
    uint64_t bin_size;

    // NULL until allocated by clients.c / checkpoint.c
    struct job_log  *log;
    struct job_ckpt *ckpt;
} job_t;

typedef struct worker {
    uint32_t       id;
    conn_t         conn;                 // conn.fd == -1 once disconnected
    char           ip[64];
    char           hostname[MAX_NAME_LEN];
    worker_state_t state;

    uint32_t cores_total, ram_total_mb, gpu_total;
    uint32_t cores_free,  ram_free_mb,  gpu_free;

    uint8_t  cpu_load;                   // 0..100 from the last heartbeat
    uint64_t last_heartbeat_ms;
    uint32_t missed_heartbeats;

    uint32_t n_running;                  // jobs currently placed here
    uint32_t running[MAX_JOBS_PER_WORKER];

    struct worker_cache *cache;          // binaries.c
} worker_t;

typedef struct client {
    uint32_t id;
    conn_t   conn;
    char     ip[64];
    char     user[USERNAME_MAX + 1];
    uint32_t follow_job;                 // job id for `logs -f`, 0 = none
} client_t;

typedef struct {
    sched_algo_t algo;
    uint16_t     tcp_port;
    uint16_t     discovery_port;

    // Jobs: jobs[id] for id in 1..n_jobs. Index 0 is unused. Job structs
    // are never freed or moved, so job_t pointers stay valid.
    job_t  **jobs;
    uint32_t n_jobs;
    uint32_t jobs_cap;

    // Workers and clients. Slots may be NULL after removal.
    worker_t *workers[MAX_WORKERS];
    uint32_t  n_workers;                 // slots used, including NULL ones
    uint32_t  next_worker_id;

    client_t *clients[MAX_CLIENTS];
    uint32_t  n_clients;
    uint32_t  next_client_id;

    int pass_requested;                  // set by sched_request_pass()
} sched_state_t;

extern sched_state_t g_sched;            // defined in server.c

// ---- server.c, main.c ----

/* Runs the poll() loop. Calls workers_tick() and cron_tick() every
 * iteration, and sched_pass() when requested or every SCHEDULE_TICK_MS.
 * Returns only on a fatal error. */
int server_run(void);

// ---- jobs.c ----

job_t   *job_find(uint32_t id);

/* Creates a job from a SUBMIT. Fills resp in every case. Returns NULL on
 * failure (QUEUE_FULL, bad dependency, bad request). cron_id/cron_run are
 * 0 for jobs a user submitted directly. */
job_t *jobs_submit(const msg_submit_t *req, const char *user,
                   uint32_t owner_client_id, uint32_t cron_id,
                   uint32_t cron_run, msg_submit_resp_t *resp);

/* The ONLY way to change job->state. Logs
 * "Job N OLD -> NEW (why)", records timestamps, requests a pass when a
 * job becomes QUEUED, and on terminal states calls deps_on_job_terminal()
 * and clients_job_ended(). Does not send events: callers do that. */
void job_set_state(job_t *job, job_state_t to, const char *why);

/* Give the job's cores/RAM/GPUs back to its worker (worker_release) and
 * clear worker_id, pid and kill_pending. Safe to call twice. Call it
 * before moving a job off a worker by any route other than the two
 * functions below, which already do it. */
void jobs_detach(job_t *job);

/* Put a job back in QUEUED (after rescue, preemption or migration). Calls
 * jobs_detach(). Never refused, even when the queue is full. */
void jobs_requeue(job_t *job, const char *why);

// Number of jobs counted against JOB_QUEUE_CAPACITY.
uint32_t jobs_queue_len(void);

/* `cancel <id>` (job may be NULL). Appends the answer to reply and
 * returns 0, or -1 if the job is unknown or already finished. A RUNNING
 * job becomes CANCELLED as soon as the kill is sent; its resources are
 * released when JOB_FINISHED arrives. Sends the owner the event. */
int jobs_cancel(job_t *job, const char *by_user, wbuf_t *reply);

void jobs_on_started(worker_t *w, const msg_job_started_t *m);

// Releases resources (jobs_detach), then COMPLETED / FAILED / requeue.
void jobs_on_finished(worker_t *w, const msg_job_finished_t *m);

// ---- deps.c ----

/* Turns req->deps (job ids and g<id> groups) into job->dep_ids. Unknown
 * ids are an error: returns -1 and writes the reason into err. */
int deps_resolve(job_t *job, const msg_submit_t *req, char *err, size_t errcap);

// 1 if every dependency is COMPLETED.
int deps_satisfied(const job_t *job);

/* Called by job_set_state() when any job reaches a terminal state.
 * Promotes WAITING jobs to QUEUED, or cancels them (cascading) if this
 * job FAILED, FAILED_PERMANENT or was CANCELLED. */
void deps_on_job_terminal(job_t *job);

// ---- policy.c ----

void sched_request_pass(void);
void sched_pass(void);                   // called only by server.c

/* Places a job on a chosen worker: worker_reserve(),
 * checkpoint_send_restore(), binaries_send_assign(), state RUNNING and
 * the "RUNNING on Worker N" event. 0 ok, -1 if sending failed. */
int sched_start_job(job_t *job, worker_t *w);

// Effective priority after aging (PRIORITY mode), 1..3.
uint8_t sched_effective_prio(const job_t *job, uint64_t now);

// ---- clients.c ----

/* Takes ownership of conn: copy *conn into the new client (its buffers
 * move with it). hello is the first message (CLIENT_HELLO). Returns NULL
 * and calls conn_close(conn) if the hello is invalid. */
client_t *clients_add(conn_t *conn, const msg_t *hello);
void      clients_on_message(client_t *c, const msg_t *m);
void      clients_on_disconnect(client_t *c);     // conn_close(), remove, free c
client_t *client_find(uint32_t id);
int       client_send(client_t *c, uint16_t type, const wbuf_t *payload);

// "[Event] ..." to the job's owner (see clients.c for reconnect rules).
void clients_event(const job_t *job, const char *fmt, ...) OSN_PRINTF(2, 3);

// "[Event] ..." to every connection logged in as user.
void clients_event_user(const char *user, uint32_t job_id, const char *fmt, ...)
    OSN_PRINTF(3, 4);

// New output from the worker: keep the last 64 KB and forward to followers.
void clients_job_output(job_t *job, const uint8_t *data, uint32_t len);

// Job reached a terminal state: send LOG_END to anyone following it.
void clients_job_ended(job_t *job);

// ---- workers.c ----

/* Takes ownership of conn, same rules as clients_add(). reg is the first
 * message (WORKER_REGISTER). Assigns the next id, sends REGISTER_ACK,
 * logs the connection. */
worker_t *workers_add(conn_t *conn, const msg_t *reg);
void      workers_on_message(worker_t *w, const msg_t *m);

/* Connection lost: conn_close(&w->conn) so conn.fd becomes -1. The
 * worker_t stays in g_sched.workers (shown by `nodes`). Whether it goes
 * DEAD now or after the heartbeat timeout, and rescuing its jobs, is
 * decided in workers.c. A drained worker leaving is not a failure. */
void      workers_on_disconnect(worker_t *w);
worker_t *worker_find(uint32_t id);
int       worker_send(worker_t *w, uint16_t type, const wbuf_t *payload);

// Heartbeat timeouts: ALIVE -> SUSPECTED -> DEAD. Called every loop.
void workers_tick(uint64_t now);

// ALIVE and not DRAINING: allowed to receive new jobs.
int worker_is_eligible(const worker_t *w);

// Enough free cores, RAM and GPUs for this job right now.
int worker_fits(const worker_t *w, const job_t *job);

// Book or return a job's cores/RAM/GPUs and its slot in w->running.
void worker_reserve(worker_t *w, job_t *job);
void worker_release(worker_t *w, job_t *job);

// Send KILL_JOB and set job->kill_pending / kill_requested_by.
int worker_kill_job(worker_t *w, job_t *job, kill_reason_t why, const char *by_user);

/* Worker went DEAD: every job on it goes RUNNING -> LOST, then QUEUED
 * (jobs_requeue, attempt + 1) or FAILED_PERMANENT after MAX_JOB_ATTEMPTS
 * (jobs_detach first). Sends the owner events. */
void workers_rescue_jobs(worker_t *w);

// ---- binaries.c ----

/* At submit: decide BIN_PATH or BIN_FILE, hash the file, fill
 * job->bin_mode / bin_hash / bin_size. */
void binaries_prepare_job(job_t *job);

// 1 if this worker is known to have the job's binary cached.
int binaries_worker_has(const worker_t *w, const job_t *job);

/* Build and send ASSIGN_JOB: full file, "already cached" hash, or a PATH
 * command. Logs which one. 0 ok, -1 on error. */
int binaries_send_assign(job_t *job, worker_t *w);

void binaries_on_inventory(worker_t *w, const msg_cache_inventory_t *m);
void binaries_on_cache_miss(worker_t *w, const msg_cache_miss_t *m);
void binaries_worker_free(worker_t *w);

// ---- checkpoint.c ----

void checkpoint_store(job_t *job, const msg_checkpoint_t *m);

// Send CHECKPOINT_RESTORE before ASSIGN_JOB. No-op if none. 0 ok, -1 error.
int checkpoint_send_restore(job_t *job, worker_t *w);

// Append "Checkpoint #N, X bytes, Y s ago" (or nothing) for `status`.
void checkpoint_describe(const job_t *job, wbuf_t *out);

/* `migrate <id>`: validate, set job->avoid_worker_id, send
 * KILL_JOB(MIGRATE). Appends the answer to reply. 0 ok, -1 error. */
int checkpoint_migrate(job_t *job, const char *by_user, wbuf_t *reply);

// ---- cron.c ----

/* `submit ... -every N`. Returns the new template id (starting at 1), or
 * 0 with the reason in err (e.g. combined with -depends-on). The first
 * copy is injected right away. */
uint32_t cron_register(const msg_submit_t *req, const char *user,
                       uint32_t owner_client_id, char *err, size_t errcap);

// Inject copies of due templates via jobs_submit(). Called every loop.
void cron_tick(uint64_t now);

// `crons`: append the table (id, interval, runs, user, command).
void cron_list(wbuf_t *out);

/* `cancel-cron <id>`: stop future copies. Appends the answer to reply.
 * 0 ok, -1 for an unknown or already-cancelled id. */
int cron_cancel(uint32_t template_id, const char *by_user, wbuf_t *reply);

#endif // OSN_SCHED_H
