/*
 * policy.c - The scheduling pass (Sections 4B, 4D, 10, 11, 13, 14).
 *
 * Follows the spec's "Order of Scheduling Decisions":
 *   order queued jobs (aging under PRIORITY), then for each job:
 *   preemption hold -> user quota -> match workers -> choose one ->
 *   if nothing matched: preempt (priority 1), stop (FIFO) or move on.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sched.h"
#include "util.h"

void sched_request_pass(void)
{
    g_sched.pass_requested = 1;
}

uint8_t sched_effective_prio(const job_t *job, uint64_t now)
{
    if (g_sched.algo != ALGO_PRIORITY || now <= job->queued_since_ms)
        return job->prio;
    uint64_t boosts = (now - job->queued_since_ms) / 1000 / AGING_INTERVAL_SEC;
    if (boosts >= (uint64_t)(job->prio - PRIO_HIGHEST))
        return PRIO_HIGHEST;
    return (uint8_t)(job->prio - boosts);
}

// ---- ordering ----

typedef struct {
    job_t  *job;
    uint8_t eff_prio;
} queued_t;

static int cmp_fifo(const void *a, const void *b)
{
    const queued_t *x = a, *y = b;
    return (x->job->id > y->job->id) - (x->job->id < y->job->id);
}

static int cmp_priority(const void *a, const void *b)
{
    const queued_t *x = a, *y = b;
    if (x->eff_prio != y->eff_prio)
        return (int)x->eff_prio - (int)y->eff_prio;
    return cmp_fifo(a, b);
}

// QUEUED jobs in the order this pass tries them. Caller frees.
static queued_t *ordered_queue(uint64_t now, uint32_t *n_out)
{
    uint32_t n = 0;
    queued_t *q = malloc((g_sched.n_jobs + 1) * sizeof *q);
    if (!q) {
        *n_out = 0;
        return NULL;
    }
    for (uint32_t id = 1; id <= g_sched.n_jobs; id++) {
        job_t *j = g_sched.jobs[id];
        if (j->state == JOB_QUEUED) {
            q[n].job = j;
            q[n].eff_prio = sched_effective_prio(j, now);
            n++;
        }
    }
    qsort(q, n, sizeof *q, g_sched.algo == ALGO_PRIORITY ? cmp_priority : cmp_fifo);
    *n_out = n;
    return q;
}

// ---- fair-share quotas (Section 11) ----

typedef struct {
    const char *user;
    uint32_t    cores_held;   // cores of this user's RUNNING jobs
} user_use_t;

typedef struct {
    user_use_t *users;
    uint32_t    n_users;
    uint32_t    cluster_cores; // all workers that aren't DEAD
} quota_t;

static user_use_t *quota_user(quota_t *qt, const char *user)
{
    for (uint32_t i = 0; i < qt->n_users; i++) {
        if (strcmp(qt->users[i].user, user) == 0)
            return &qt->users[i];
    }
    qt->users[qt->n_users].user = user;
    qt->users[qt->n_users].cores_held = 0;
    return &qt->users[qt->n_users++];
}

static int quota_init(quota_t *qt)
{
    memset(qt, 0, sizeof *qt);
    qt->users = calloc(g_sched.n_jobs + 1, sizeof *qt->users);
    if (!qt->users)
        return -1;

    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        worker_t *w = g_sched.workers[i];
        if (w && w->state != WORKER_DEAD)
            qt->cluster_cores += w->cores_total;
    }
    for (uint32_t id = 1; id <= g_sched.n_jobs; id++) {
        job_t *j = g_sched.jobs[id];
        if (j->state == JOB_RUNNING)
            quota_user(qt, j->user)->cores_held += j->cores;
    }
    return 0;
}

// Strictly more than QUOTA_PERCENT of the cluster's cores. Exactly 50% is fine.
static int quota_over(quota_t *qt, const char *user)
{
    uint64_t held = quota_user(qt, user)->cores_held;
    return qt->cluster_cores > 0 && held * 100 > (uint64_t)qt->cluster_cores * QUOTA_PERCENT;
}

// First still-QUEUED job of a different user who is not over quota, or NULL.
static job_t *quota_rival(quota_t *qt, const job_t *job, const queued_t *q, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        job_t *other = q[i].job;
        if (other->state == JOB_QUEUED && strcmp(other->user, job->user) != 0 &&
            !quota_over(qt, other->user))
            return other;
    }
    return NULL;
}

/* Remember which (skipped, favored) pairs were logged, so the same skip
 * isn't logged again on every pass. */
#define QUOTA_LOG_SLOTS 256
static uint32_t g_logged_pairs[QUOTA_LOG_SLOTS][2];
static uint32_t g_n_logged_pairs;

static void quota_log_skip(const job_t *skipped, const job_t *favored)
{
    for (uint32_t i = 0; i < g_n_logged_pairs; i++) {
        if (g_logged_pairs[i][0] == skipped->id && g_logged_pairs[i][1] == favored->id)
            return;
    }
    if (g_n_logged_pairs == QUOTA_LOG_SLOTS)
        g_n_logged_pairs = 0;
    g_logged_pairs[g_n_logged_pairs][0] = skipped->id;
    g_logged_pairs[g_n_logged_pairs][1] = favored->id;
    g_n_logged_pairs++;

    log_line("Skipping Job %u (user %s, quota exceeded) in favor of Job %u (user %s)",
             skipped->id, skipped->user, favored->id, favored->user);
}

// ---- matching and choosing a worker (Sections 4D, 13, 14) ----

typedef struct {
    worker_t *w;
    int       idle;
    int       cached;
} cand_t;

// < 0 if a is the better choice. Order: idle > cached > CPU > fewest jobs > id.
static int cand_cmp(const cand_t *a, const cand_t *b)
{
    if (a->idle != b->idle)
        return b->idle - a->idle;
    if (a->cached != b->cached)
        return b->cached - a->cached;
    if (a->w->cpu_load != b->w->cpu_load)
        return (int)a->w->cpu_load - (int)b->w->cpu_load;
    if (a->w->n_running != b->w->n_running)
        return (int)a->w->n_running - (int)b->w->n_running;
    return a->w->id < b->w->id ? -1 : 1;
}

// Workers that qualify for this job right now (step 2 of the pass).
static uint32_t match_workers(const job_t *job, cand_t *out)
{
    uint32_t n = 0;
    int avoided = 0;

    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        worker_t *w = g_sched.workers[i];
        if (!w || w->conn.fd < 0 || !worker_is_eligible(w) || !worker_fits(w, job))
            continue;
        // A migrated job skips the worker it left, unless that's the only option.
        if (w->id == job->avoid_worker_id) {
            avoided = 1;
            continue;
        }
        out[n].w = w;
        out[n].idle = w->n_running == 0;
        out[n].cached = job->bin_mode == BIN_FILE && binaries_worker_has(w, job);
        n++;
    }
    if (n == 0 && avoided) {
        worker_t *w = worker_find(job->avoid_worker_id);
        out[0].w = w;
        out[0].idle = w->n_running == 0;
        out[0].cached = job->bin_mode == BIN_FILE && binaries_worker_has(w, job);
        n = 1;
    }
    return n;
}

// Why the winner beat the runner-up, in the spec's log wording.
static void explain_choice(const cand_t *win, const cand_t *other, char *buf, size_t cap)
{
    if (win->idle != other->idle)
        snprintf(buf, cap, "idle vs busy");
    else if (win->cached != other->cached)
        snprintf(buf, cap, "binary cached vs not cached, both %s", win->idle ? "idle" : "busy");
    else if (win->w->cpu_load != other->w->cpu_load)
        snprintf(buf, cap, "CPU %u%% vs %u%%", win->w->cpu_load, other->w->cpu_load);
    else if (win->w->n_running != other->w->n_running)
        snprintf(buf, cap, "%u vs %u running jobs", win->w->n_running, other->w->n_running);
    else
        snprintf(buf, cap, "tied on every criterion, lower id");
}

static worker_t *choose_worker(const job_t *job, cand_t *c, uint32_t n)
{
    uint32_t best = 0;
    for (uint32_t i = 1; i < n; i++) {
        if (cand_cmp(&c[i], &c[best]) < 0)
            best = i;
    }

    if (n == 1) {
        log_line("Job %u -> Worker %u (only qualifying worker)", job->id, c[best].w->id);
        return c[best].w;
    }

    uint32_t second = best == 0 ? 1 : 0;
    for (uint32_t i = 0; i < n; i++) {
        if (i != best && cand_cmp(&c[i], &c[second]) < 0)
            second = i;
    }
    char why[96];
    explain_choice(&c[best], &c[second], why, sizeof why);
    log_line("Job %u -> Worker %u (chosen over %u: %s)", job->id, c[best].w->id,
             c[second].w->id, why);
    return c[best].w;
}

int sched_start_job(job_t *job, worker_t *w)
{
    worker_reserve(w, job);
    job->worker_id = w->id;

    // Checkpoint first, then the binary (end of "Order of Scheduling Decisions").
    if (checkpoint_send_restore(job, w) != 0 || binaries_send_assign(job, w) != 0) {
        log_line("Could not send Job %u to Worker %u; it stays QUEUED.", job->id, w->id);
        jobs_detach(job);
        return -1;
    }

    job->avoid_worker_id = 0;
    char why[64];
    snprintf(why, sizeof why, "on Worker %u, attempt %u", w->id, job->attempt);
    job_set_state(job, JOB_RUNNING, why);

    if (job->attempt > 1)
        clients_event(job, "Job %u (attempt %u) RUNNING on Worker %u.", job->id, job->attempt, w->id);
    else
        clients_event(job, "Job %u RUNNING on Worker %u.", job->id, w->id);
    return 0;
}

// ---- preemption (Section 10) ----

typedef struct {
    uint32_t cores, ram_mb, gpu;
} res_t;

static void res_add(res_t *r, const job_t *j)
{
    r->cores += j->cores;
    r->ram_mb += j->ram_mb;
    r->gpu += j->gpu;
}

static int res_covers(const res_t *r, const job_t *j)
{
    return r->cores >= j->cores && r->ram_mb >= j->ram_mb && r->gpu >= j->gpu;
}

// Lowest priority (highest number) first; among equals, newest first.
static int cmp_victim(const void *a, const void *b)
{
    const job_t *x = *(job_t *const *)a, *y = *(job_t *const *)b;
    if (x->prio != y->prio)
        return (int)y->prio - (int)x->prio;
    return (y->id > x->id) - (y->id < x->id);
}

/* Victims on w that free just enough for job, in kill order. Returns the
 * count, 0 if victims already being killed for this job are enough, or
 * -1 if preempting on w can't make room. */
static int plan_preemption(const job_t *job, const worker_t *w, job_t **victims)
{
    if (w->cores_total < job->cores || w->ram_total_mb < job->ram_mb || w->gpu_total < job->gpu)
        return -1;

    res_t avail = { w->cores_free, w->ram_free_mb, w->gpu_free };
    uint32_t n = 0;

    for (uint32_t i = 0; i < w->n_running; i++) {
        job_t *r = job_find(w->running[i]);
        if (!r)
            continue;
        if (r->kill_pending == KILL_PREEMPT && r->held_for_job == job->id)
            res_add(&avail, r);   // already on its way out for this job
        else if (r->state == JOB_RUNNING && r->preemptible && !r->kill_pending &&
                 r->prio > job->prio)
            victims[n++] = r;
    }
    if (res_covers(&avail, job))
        return 0;

    qsort(victims, n, sizeof *victims, cmp_victim);
    for (uint32_t k = 0; k < n; k++) {
        res_add(&avail, victims[k]);
        if (res_covers(&avail, job))
            return (int)(k + 1);
    }
    return -1;
}

// 1 if preemption is under way for this job (now or from an earlier pass).
static int try_preempt(job_t *job)
{
    job_t   *victims[MAX_JOBS_PER_WORKER], *best_victims[MAX_JOBS_PER_WORKER];
    worker_t *best = NULL;
    int       best_n = -1;

    for (uint32_t i = 0; i < g_sched.n_workers; i++) {
        worker_t *w = g_sched.workers[i];
        if (!w || w->conn.fd < 0 || !worker_is_eligible(w))
            continue;
        int n = plan_preemption(job, w, victims);
        if (n == 0)
            return 1;   // enough is already being freed; wait for it
        if (n > 0 && (best_n < 0 || n < best_n)) {
            best = w;
            best_n = n;
            memcpy(best_victims, victims, (size_t)n * sizeof *victims);
        }
    }
    if (!best)
        return 0;

    for (int k = 0; k < best_n; k++) {
        job_t *v = best_victims[k];
        log_line("Job %u (priority %u) preempting Job %u (user %s, priority %u) on Worker %u",
                 job->id, job->prio, v->id, v->user, v->prio, best->id);
        // Held so it can't grab the freed resources back before this job starts.
        v->held_for_job = job->id;
        worker_kill_job(best, v, KILL_PREEMPT, "scheduler");
    }
    return 1;
}

// ---- the pass ----

void sched_pass(void)
{
    uint64_t now = now_ms();
    uint32_t n;
    queued_t *q = ordered_queue(now, &n);
    if (!q || n == 0) {
        free(q);
        return;
    }

    quota_t qt;
    if (quota_init(&qt) != 0) {
        free(q);
        return;
    }
    cand_t cands[MAX_WORKERS];

    for (uint32_t i = 0; i < n; i++) {
        job_t *job = q[i].job;
        if (job->state != JOB_QUEUED)
            continue;

        // 1. Preempted job waits until the priority 1 job that displaced it starts.
        if (job->held_for_job != 0)
            continue;

        // 2. User quota.
        if (quota_over(&qt, job->user)) {
            job_t *rival = quota_rival(&qt, job, q, n);
            if (rival) {
                quota_log_skip(job, rival);
                continue;
            }
        }

        // 3 + 4. Match and choose.
        uint32_t nc = match_workers(job, cands);
        if (nc > 0) {
            worker_t *w = choose_worker(job, cands, nc);
            if (sched_start_job(job, w) == 0)
                quota_user(&qt, job->user)->cores_held += job->cores;
            continue;
        }

        // 5. No match.
        if (job->prio == PRIO_HIGHEST)
            try_preempt(job);
        if (g_sched.algo == ALGO_FIFO)
            break;   // the oldest job blocks everything behind it
    }

    free(qt.users);
    free(q);
}
