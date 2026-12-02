/*
 * deps.c - Job dependencies and groups.
 *
 * Dependencies are resolved at submission time:
 *   - A job dependency adds one existing job ID.
 *   - A group dependency expands to all jobs currently in that group.
 *
 * The resulting IDs are stored in job->dep_ids. Later additions to a
 * group do not change dependencies that have already been resolved.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sched.h"

// Write an error message safely, including when err is NULL.
static void set_error(char *err, size_t errcap, const char *message)
{
    if (err && errcap > 0)
        snprintf(err, errcap, "%s", message);
}

// Check whether an ID is already in the resolved dependency list.
static int dep_id_exists(const uint32_t *ids, uint32_t n, uint32_t id)
{
    for (uint32_t i = 0; i < n; i++) {
        if (ids[i] == id)
            return 1;
    }

    return 0;
}

/*
 * Resolve the dependencies in req into job->dep_ids.
 *
 * This function is called before the new job receives an ID, so all
 * valid dependencies must refer to jobs already in g_sched.
 */
int deps_resolve(job_t *job, const msg_submit_t *req,
                 char *err, size_t errcap)
{
    if (!job || !req) {
        set_error(err, errcap, "Invalid dependency request.");
        return -1;
    }

    job->dep_ids = NULL;
    job->n_dep_ids = 0;

    if (req->n_deps > MAX_DEPS) {
        set_error(err, errcap, "Too many dependencies.");
        return -1;
    }

    /*
     * No valid dependency can refer to more jobs than currently exist.
     * Allocate enough space for the maximum possible expanded list.
     */
    uint32_t *ids = NULL;

    if (g_sched.n_jobs > 0) {
        ids = malloc((size_t)g_sched.n_jobs * sizeof(*ids));

        if (!ids) {
            set_error(err, errcap, "Out of memory resolving dependencies.");
            return -1;
        }
    }

    uint32_t n_ids = 0;

    for (uint32_t i = 0; i < req->n_deps; i++) {
        const uint32_t ref_id = req->deps[i].id;
        const uint8_t is_group = req->deps[i].is_group;

        if (ref_id == 0 || (is_group != 0 && is_group != 1)) {
            set_error(err, errcap, "Invalid dependency ID.");
            free(ids);
            return -1;
        }

        if (!is_group) {
            // A normal dependency must refer to an existing job.
            job_t *dep = job_find(ref_id);

            if (!dep) {
                char message[128];
                snprintf(message, sizeof(message),
                         "Dependency Job %u does not exist.", ref_id);
                set_error(err, errcap, message);
                free(ids);
                return -1;
            }

            // Avoid duplicate dependencies.
            if (!dep_id_exists(ids, n_ids, ref_id))
                ids[n_ids++] = ref_id;

        } else {
            /*
             * A group dependency expands to every existing job whose
             * group_id matches ref_id.
             */
            int group_found = 0;

            for (uint32_t id = 1; id <= g_sched.n_jobs; id++) {
                job_t *member = g_sched.jobs[id];

                if (member->group_id != ref_id)
                    continue;

                group_found = 1;

                if (!dep_id_exists(ids, n_ids, member->id))
                    ids[n_ids++] = member->id;
            }

            if (!group_found) {
                char message[128];
                snprintf(message, sizeof(message),
                         "Dependency group %u does not exist.", ref_id);
                set_error(err, errcap, message);
                free(ids);
                return -1;
            }
        }
    }

    if (n_ids == 0) {
        free(ids);
        ids = NULL;
    } else {
        // Keep the allocation proportional to the actual dependency count.
        uint32_t *smaller = realloc(ids, (size_t)n_ids * sizeof(*ids));

        if (smaller)
            ids = smaller;
    }

    job->dep_ids = ids;
    job->n_dep_ids = n_ids;

    if (err && errcap > 0)
        err[0] = '\0';

    return 0;
}

/*
 * Return 1 only when every dependency has COMPLETED.
 *
 * A failed, cancelled, or otherwise unfinished dependency does not
 * satisfy the dependency condition.
 */
int deps_satisfied(const job_t *job)
{
    if (!job)
        return 0;

    for (uint32_t i = 0; i < job->n_dep_ids; i++) {
        job_t *dep = job_find(job->dep_ids[i]);

        if (!dep || dep->state != JOB_COMPLETED)
            return 0;
    }

    return 1;
}

// Return 1 if any dependency has failed or been cancelled.
static int deps_any_failed(const job_t *job)
{
    for (uint32_t i = 0; i < job->n_dep_ids; i++) {
        job_t *dep = job_find(job->dep_ids[i]);

        if (!dep)
            return 1;

        if (dep->state == JOB_FAILED ||
            dep->state == JOB_FAILED_PERMANENT ||
            dep->state == JOB_CANCELLED)
            return 1;
    }

    return 0;
}

// Return 1 if job directly depends on dependency_id.
static int depends_on(const job_t *job, uint32_t dependency_id)
{
    for (uint32_t i = 0; i < job->n_dep_ids; i++) {
        if (job->dep_ids[i] == dependency_id)
            return 1;
    }

    return 0;
}

/*
 * Called whenever a job reaches a terminal state.
 *
 * Examine its direct dependents:
 *   - If any dependency has failed or been cancelled, cancel the
 *     dependent job.
 *   - If every dependency has completed, promote the dependent job
 *     from WAITING to QUEUED.
 *
 * job_set_state() invokes this function again for terminal transitions,
 * which naturally propagates cancellation down dependency chains. The
 * event is sent before the state change so owners see a chain cancelled
 * from the top down.
 */
void deps_on_job_terminal(job_t *job)
{
    if (!job || !job_state_is_terminal(job->state))
        return;

    const char *job_state = job_state_name(job->state);

    for (uint32_t id = 1; id <= g_sched.n_jobs; id++) {
        job_t *dependent = g_sched.jobs[id];

        if (dependent->state != JOB_WAITING)
            continue;

        // Only process jobs that directly depend on this job.
        if (!depends_on(dependent, job->id))
            continue;

        if (deps_any_failed(dependent)) {
            char why[128];

            snprintf(why, sizeof(why), "dependency Job %u %s",
                     job->id, job_state);

            clients_event(dependent,
                          "Job %u moved from WAITING to CANCELLED "
                          "(dependency Job %u %s).",
                          dependent->id, job->id, job_state);

            job_set_state(dependent, JOB_CANCELLED, why);

        } else if (deps_satisfied(dependent)) {
            clients_event(dependent,
                          "Job %u moved from WAITING to QUEUED "
                          "(dependency Job %u completed).",
                          dependent->id, job->id);

            job_set_state(dependent, JOB_QUEUED, "dependency satisfied");
        }
    }
}
