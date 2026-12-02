#include "states.h"

#include <string.h>

const char *job_state_name(job_state_t s)
{
    switch (s) {
    case JOB_WAITING:          return "WAITING";
    case JOB_QUEUED:           return "QUEUED";
    case JOB_RUNNING:          return "RUNNING";
    case JOB_COMPLETED:        return "COMPLETED";
    case JOB_FAILED:           return "FAILED";
    case JOB_CANCELLED:        return "CANCELLED";
    case JOB_LOST:             return "LOST";
    case JOB_FAILED_PERMANENT: return "FAILED_PERMANENT";
    default:                   return "UNKNOWN";
    }
}

int job_state_is_terminal(job_state_t s)
{
    return s == JOB_COMPLETED || s == JOB_FAILED ||
           s == JOB_CANCELLED || s == JOB_FAILED_PERMANENT;
}

const char *worker_state_name(worker_state_t s)
{
    switch (s) {
    case WORKER_ALIVE:     return "ALIVE";
    case WORKER_SUSPECTED: return "SUSPECTED";
    case WORKER_DEAD:      return "DEAD";
    case WORKER_DRAINING:  return "DRAINING";
    default:               return "UNKNOWN";
    }
}

const char *sched_algo_name(sched_algo_t a)
{
    return a == ALGO_PRIORITY ? "PRIORITY" : "FIFO";
}

int sched_algo_parse(const char *s, sched_algo_t *out)
{
    if (strcmp(s, "FIFO") == 0) {
        *out = ALGO_FIFO;
        return 0;
    }
    if (strcmp(s, "PRIORITY") == 0) {
        *out = ALGO_PRIORITY;
        return 0;
    }
    return -1;
}

const char *job_outcome_name(job_outcome_t o)
{
    switch (o) {
    case OUTCOME_COMPLETED: return "COMPLETED";
    case OUTCOME_FAILED:    return "FAILED";
    case OUTCOME_CANCELLED: return "CANCELLED";
    case OUTCOME_PREEMPTED: return "PREEMPTED";
    case OUTCOME_MIGRATED:  return "MIGRATED";
    default:                return "UNKNOWN";
    }
}

const char *kill_reason_name(kill_reason_t k)
{
    switch (k) {
    case KILL_CANCEL:  return "cancel";
    case KILL_PREEMPT: return "preempt";
    case KILL_MIGRATE: return "migrate";
    default:           return "unknown";
    }
}
