/*
 * worker.h - Shared state and functions of the worker's files.
 *
 * The worker is one thread running one poll() loop (main.c) over its
 * scheduler connection, so its files call each other without locks.
 * Handlers must not block for long: heartbeats are sent from that loop.
 */
#ifndef OSN_WORKER_H
#define OSN_WORKER_H

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "config.h"
#include "net.h"
#include "protocol.h"

#define WORKER_POLL_MS       100    // longest poll() wait, so timers fire on time
#define REGISTER_TIMEOUT_MS  5000   // how long to wait for REGISTER_ACK
#define RECONNECT_DELAY_MS   2000   // pause between reconnect attempts

// A struct stat's modification time with nanoseconds (named differently on macOS)
#ifdef __APPLE__
#define STAT_MTIME(st) ((st).st_mtimespec)
#else
#define STAT_MTIME(st) ((st).st_mtim)
#endif

// Exit codes of a job child that never reached the program itself
#define JOB_EXIT_SETUP_FAILED  126  // job folder or output.log failed (see output.log)
#define JOB_EXIT_EXEC_FAILED   127  // execvp() failed: command not found

/* Why the worker itself killed a job. The first three are the scheduler's
 * KILL_JOB reasons; the rest the worker decides on its own. */
typedef enum {
    WKILL_NONE    = 0,
    WKILL_CANCEL  = KILL_CANCEL,     // SIGKILL now
    WKILL_PREEMPT = KILL_PREEMPT,    // SIGKILL now
    WKILL_MIGRATE = KILL_MIGRATE,    // SIGTERM, then SIGKILL after MIGRATE_GRACE_MS
    WKILL_TIMEOUT,                   // passed its -time wall-clock deadline
    WKILL_MEMORY                     // resident memory over -ram (macOS ignores RLIMIT_AS)
} wkill_t;

// One job this worker is running. Slots are reused once a job is reaped.
typedef struct {
    int      used;
    uint32_t job_id;
    pid_t    pid;                    // also the job's process group id
    uint32_t time_sec;
    uint32_t ram_mb;
    uint64_t started_ms;
    char     bin_hash[HASH_HEX_LEN + 1];  // cached program it runs, "" if none
    uint8_t  kill_reason;            // wkill_t, WKILL_NONE unless the worker killed it
    uint64_t sigkill_at_ms;          // migrate: SIGKILL then if still alive, 0 = none
    char     dir[64];                // /tmp/osn_job_<id>

    // Watched every OUTPUT_POLL_MS (monitor.c)
    uint64_t next_poll_ms;
    int      out_fd;                 // output.log for reading, -1 until it exists
    uint64_t out_sent;               // bytes of output.log already sent
    job_telemetry_t telem;           // latest sample, sent with every heartbeat

    // Checkpoints (checkpoint.c)
    uint32_t        ckpt_seq;        // number of the last checkpoint sent or restored
    char            ckpt_hash[HASH_HEX_LEN + 1];   // its contents' hash, "" if none
    struct timespec ckpt_mtime;      // the state file as last seen
    uint64_t        ckpt_ino;
    int64_t         ckpt_size;
} wjob_t;

// A checkpoint from CHECKPOINT_RESTORE, held until its ASSIGN_JOB arrives.
typedef struct {
    uint32_t job_id;
    uint32_t seq;
    uint8_t *data;
    uint32_t len;
} ckpt_restore_t;

extern wjob_t g_jobs[MAX_JOBS_PER_WORKER];   // defined in exec.c

typedef struct {
    // Capacity offered to the scheduler. cores and ram_mb are clamped.
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t gpu;

    // Where to find the scheduler
    uint16_t discovery_port;
    int      have_fallback;          // an <ip> <port> pair was given
    char     fallback_ip[64];
    uint16_t fallback_port;

    long     online_cores;           // this machine's real core count
    int      is_root;                // jobs drop privileges only as root
    uid_t    job_uid;                // UNPRIVILEGED_USER, looked up when root
    gid_t    job_gid;

    // Scheduler connection: conn.fd == -1 while disconnected
    conn_t   conn;
    uint32_t id;                     // from REGISTER_ACK, 0 before that
    uint64_t next_heartbeat_ms;

    // Admin commands and draining (admin.c)
    int      stdin_open;             // still reading commands from stdin
    int      draining;               // no new jobs; exit once the running ones end
    uint64_t drain_since_ms;
} worker_ctx_t;

extern worker_ctx_t g_worker;      // defined in main.c

// ---- link.c ----

/* Find the scheduler (UDP discovery, then the fallback address), connect
 * and register. On success the connection is in g_worker.conn, the id is
 * set and the log tag becomes "WORKER <id>". -1 if any step failed. */
int  link_connect(void);

/* Drop the scheduler connection and forget the id. why is logged.
 * Safe to call when already disconnected. */
void link_disconnect(const char *why);

// Queue a message to the scheduler. On failure disconnects and returns -1.
int  link_send(uint16_t type, const wbuf_t *payload);

// Send a heartbeat if one is due. Called on every loop iteration.
void link_heartbeat_tick(uint64_t now);

// Block until queued messages are sent (or timeout_ms passes). 0 = all sent.
int  link_flush(int timeout_ms);

// Close the connection without logging it as lost (draining, shutting down).
void link_close(void);

// ---- admin.c ----

// Start reading admin commands from stdin.
void admin_init(void);

// stdin is readable: run whole command lines ("drain", "help").
void admin_read_stdin(void);

/* Start draining: tell the scheduler, take no new jobs, exit when the
 * running ones are done. how is shown in the log ("Ctrl+C"), or NULL. */
void drain_start(const char *how);

// Every loop iteration: once draining and idle, flush, disconnect and exit(0).
void drain_tick(uint64_t now);

// ---- exec.c ----

/* ASSIGN_JOB: fork the job into /tmp/osn_job_<id> with its output going
 * to output.log, then send JOB_STARTED. Failures are reported to the
 * scheduler as a FAILED job. */
void     exec_start_job(const msg_assign_job_t *a);

wjob_t  *jobs_find(uint32_t job_id);   // running job, or NULL
uint32_t jobs_count(void);             // jobs currently running

// ---- monitor.c ----

/* Every loop iteration: reap jobs that ended (send the rest of their
 * output, then JOB_FINISHED, then delete their folder) and send new
 * output of running jobs every OUTPUT_POLL_MS. */
void monitor_tick(uint64_t now);

// Report a job that could not be started as FAILED with this reason.
void monitor_report_failed(uint32_t job_id, const char *reason);

/* KILL_JOB from the scheduler: CANCEL and PREEMPT SIGKILL the job now;
 * MIGRATE sends SIGTERM (so it can save a checkpoint), SIGKILL 2 s later. */
void monitor_kill_job(const msg_kill_job_t *k);

// Connection lost: SIGKILL and reap every job, delete their folders.
void monitor_kill_all(const char *why);

// Delete a job folder and everything in it. Never follows symlinks.
void job_dir_remove(const char *path);

// ---- cache.c ----

// Read OSN_CACHE_DIR / OSN_CACHE_SIZE_MB and create the cache folder.
void cache_init(void);

// CACHE_INVENTORY: the hash of every cached program (on connect, after changes).
void cache_send_inventory(void);

/* BIN_FILE: check the bytes against hash and store them, evicting least
 * recently used programs if over the limit. path gets the cached copy.
 * 1 = newly stored, 0 = was already cached, -1 = not cached (run the
 * bytes directly). */
int  cache_store(const char *name, const char *hash, const uint8_t *data, uint32_t len,
                 char *path, size_t cap);

// BIN_CACHED: path of the cached copy of hash. -1 if it's gone (cache miss).
int  cache_lookup(const char *hash, char *path, size_t cap);

// A job is starting from this cached program: now the most recently used.
void cache_mark_used(const char *path);

// ---- checkpoint.c ----

// CHECKPOINT_RESTORE: keep a copy until the job's ASSIGN_JOB arrives.
void checkpoint_hold(const msg_checkpoint_t *m);

// The held restore for this job (now yours: checkpoint_free it), or NULL.
ckpt_restore_t *checkpoint_take(uint32_t job_id);
void            checkpoint_free(ckpt_restore_t *r);

// Connection lost: the new scheduler resends what it needs.
void checkpoint_clear_held(void);

// A job just started (from restore r, or NULL): set up its numbering.
void checkpoint_job_started(wjob_t *j, const ckpt_restore_t *r);

// Every CHECKPOINT_POLL_MS and once after the job ends: send a new state file.
void checkpoint_poll(wjob_t *j);

// ---- telemetry.c ----

/* Current resident memory, page faults and CPU time of a running process
 * (rss_kb, page_faults, cpu_ms; the rest of *t is left alone).
 * 0 ok, -1 if the process is gone or can't be read. */
int telemetry_read(pid_t pid, job_telemetry_t *t);

// ---- diag.c ----

/* A reaped job: set f->outcome, exit_code, term_signal and reason (the
 * crash diagnosis) from its wait status. f->cpu_ms must already be set. */
void diag_finish(const wjob_t *j, int status, msg_job_finished_t *f);

#endif // OSN_WORKER_H
