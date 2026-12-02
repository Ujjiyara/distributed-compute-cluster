/*
 * config.h - Constants shared by the scheduler, worker and client.
 *
 * Everything tunable lives here so the three programs never disagree.
 * The spec asks for the retry limit to be a constant, not a flag.
 */
#ifndef OSN_CONFIG_H
#define OSN_CONFIG_H

// ---- Discovery (Section 2C) ----
#define DEFAULT_DISCOVERY_PORT   9999
#define DISCOVERY_TIMEOUT_MS     2000   // wait per attempt
#define DISCOVERY_RETRIES        3

// ---- Heartbeats and fault tolerance (Section 4C) ----
#define HEARTBEAT_INTERVAL_MS    2000
#define SUSPECT_AFTER_MISSES     1      // ALIVE -> SUSPECTED
#define DEAD_AFTER_MISSES        3      // SUSPECTED -> DEAD (~6 s)
#define MAX_JOB_ATTEMPTS         3      // then FAILED_PERMANENT

// ---- Scheduler (Sections 4A, 4B, 11) ----
#define JOB_QUEUE_CAPACITY       1024
#define SCHEDULE_TICK_MS         1000   // scheduling pass at least this often
#define AGING_INTERVAL_SEC       10     // PRIORITY: +1 effective prio per 10 s
#define PRIO_HIGHEST             1
#define PRIO_LOWEST              3
#define QUOTA_PERCENT            50     // strictly more than this is over quota

// ---- Logs (Section 6) ----
#define LOG_BUFFER_BYTES         (64 * 1024)  // per-job output kept in scheduler

// ---- Worker job execution (Section 5) ----
#define OUTPUT_POLL_MS           500
#define CHECKPOINT_POLL_MS       500
#define MIGRATE_GRACE_MS         2000   // SIGTERM, then SIGKILL after this
#define JOB_NPROC_LIMIT          64     // RLIMIT_NPROC, shared by all jobs
#define JOB_DIR_PREFIX           "/tmp/osn_job_"
#define JOB_OUTPUT_FILE          "output.log"
#define JOB_CHECKPOINT_SUBDIR    "checkpoint"
#define CHECKPOINT_FILE          "state"
#define CHECKPOINT_MAX_BYTES     (64 * 1024)
#define CHECKPOINT_DIR_ENV       "OSN_CHECKPOINT_DIR"
#define UNPRIVILEGED_USER        "nobody"

// ---- Executable cache (Section 13) ----
#define CACHE_DIR_ENV            "OSN_CACHE_DIR"
#define CACHE_DIR_DEFAULT        "cache"
#define CACHE_SIZE_ENV           "OSN_CACHE_SIZE_MB"
#define CACHE_SIZE_DEFAULT_MB    512

// ---- Field size limits (wire protocol) ----
#define USERNAME_MAX             31     // 1..31 chars of [A-Za-z0-9_.-]
#define MAX_DEPS                 64     // entries in -depends-on
#define MAX_JOBS_PER_WORKER      64     // telemetry entries per heartbeat
#define MAX_PATH_LEN             1024
#define MAX_NAME_LEN             256
#define MAX_TEXT_LEN             512
#define HASH_HEX_LEN             64     // SHA-256 as lowercase hex

#endif // OSN_CONFIG_H
