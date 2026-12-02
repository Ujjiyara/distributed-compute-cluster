/*
 * states.h - Job and worker state machines, plus the small enums that
 * travel over the wire. All states for every milestone are defined up
 * front, as the spec asks.
 */
#ifndef OSN_STATES_H
#define OSN_STATES_H

// Job lifecycle (Section 1, "Job states"). Values are sent on the wire.
typedef enum {
    JOB_WAITING = 0,       // blocked on dependencies (Section 8)
    JOB_QUEUED,            // waiting for a worker
    JOB_RUNNING,           // executing on a worker
    JOB_COMPLETED,         // exit code 0
    JOB_FAILED,            // non-zero exit, signal, timeout, ...
    JOB_CANCELLED,         // by user or failed dependency
    JOB_LOST,              // transient: its worker went DEAD
    JOB_FAILED_PERMANENT,  // exceeded MAX_JOB_ATTEMPTS
    JOB_STATE_COUNT
} job_state_t;

// Worker lifecycle (Sections 4C and 9).
typedef enum {
    WORKER_ALIVE = 0,
    WORKER_SUSPECTED,
    WORKER_DEAD,
    WORKER_DRAINING,
    WORKER_STATE_COUNT
} worker_state_t;

typedef enum {
    ALGO_FIFO = 0,
    ALGO_PRIORITY
} sched_algo_t;

// How the executable reaches the worker in ASSIGN_JOB (Section 13).
typedef enum {
    BIN_PATH = 0,   // bare command found in PATH: execvp(name), no transfer
    BIN_FILE,       // full file contents included in the message
    BIN_CACHED      // worker should already have <hash> in its cache
} bin_mode_t;

// Why the scheduler asks a worker to kill a job (KILL_JOB).
typedef enum {
    KILL_CANCEL = 1,   // SIGKILL now (Section 5C)
    KILL_PREEMPT,      // SIGKILL now (Section 10)
    KILL_MIGRATE       // SIGTERM, then SIGKILL after MIGRATE_GRACE_MS (14)
} kill_reason_t;

// How a job ended on the worker (JOB_FINISHED).
typedef enum {
    OUTCOME_COMPLETED = 0,  // exited with code 0
    OUTCOME_FAILED,         // see exit_code / term_signal / reason
    OUTCOME_CANCELLED,      // killed because of KILL_CANCEL
    OUTCOME_PREEMPTED,      // killed because of KILL_PREEMPT
    OUTCOME_MIGRATED        // killed because of KILL_MIGRATE
} job_outcome_t;

// Result code in SUBMIT_RESP.
typedef enum {
    SUBMIT_OK = 0,
    SUBMIT_QUEUE_FULL,
    SUBMIT_BAD_REQUEST,      // missing/invalid flags, unreadable binary, ...
    SUBMIT_BAD_DEPENDENCY,   // unknown job id or group id
    SUBMIT_CRON_REGISTERED   // -every: template_id is set, job_id is 0
} submit_status_t;

// Why the scheduler ended a logs stream (LOG_END).
typedef enum {
    LOGEND_SNAPSHOT = 0,  // plain `logs <id>`: everything so far was sent
    LOGEND_FINISHED,      // followed job reached a terminal state
    LOGEND_NO_SUCH_JOB
} log_end_reason_t;

const char *job_state_name(job_state_t s);
int         job_state_is_terminal(job_state_t s);
const char *worker_state_name(worker_state_t s);
const char *sched_algo_name(sched_algo_t a);
int         sched_algo_parse(const char *s, sched_algo_t *out); // 0 ok, -1 bad
const char *job_outcome_name(job_outcome_t o);
const char *kill_reason_name(kill_reason_t k);

#endif // OSN_STATES_H
