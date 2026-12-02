/*
 * monitor.c - Watching and killing running jobs (Sections 5A-5D).
 *
 * Every loop iteration: reap jobs that ended, SIGKILL jobs past their
 * wall-clock deadline (RLIMIT_CPU misses jobs that mostly sleep), and
 * every OUTPUT_POLL_MS send whatever is new in each job's output.log.
 * When a job ends, the rest of its output goes first, then JOB_FINISHED,
 * then its folder is deleted.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "log.h"
#include "util.h"
#include "worker.h"

#define OUTPUT_CHUNK     (64 * 1024)
#define OUTPUT_PER_TICK  (16 * OUTPUT_CHUNK)   // so one chatty job can't stall the loop

void job_dir_remove(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);   // files and symlinks alike: a symlink is never followed
        return;
    }

    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            char child[MAX_PATH_LEN];
            if (snprintf(child, sizeof child, "%s/%s", path, e->d_name) < (int)sizeof child)
                job_dir_remove(child);
        }
        closedir(d);
    }
    rmdir(path);
}

/* Send output.log bytes the scheduler hasn't had yet, up to limit bytes
 * (0 = all of it). */
static void send_new_output(wjob_t *j, size_t limit)
{
    if (j->out_fd < 0) {
        char path[sizeof j->dir + sizeof JOB_OUTPUT_FILE + 1];
        snprintf(path, sizeof path, "%s/%s", j->dir, JOB_OUTPUT_FILE);
        j->out_fd = open(path, O_RDONLY | O_CLOEXEC);
        if (j->out_fd < 0)
            return;   // the child hasn't created it yet
    }

    static uint8_t buf[OUTPUT_CHUNK];
    size_t sent = 0;

    while (g_worker.conn.fd >= 0 && (limit == 0 || sent < limit)) {
        ssize_t n = pread(j->out_fd, buf, sizeof buf, (off_t)j->out_sent);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;

        msg_job_data_t d = { .job_id = j->job_id, .data = buf, .data_len = (uint32_t)n };
        wbuf_t b;
        wbuf_init(&b);
        msg_encode_job_data(&b, &d);
        link_send(MSG_JOB_OUTPUT, &b);
        wbuf_free(&b);

        j->out_sent += (uint64_t)n;
        sent += (size_t)n;
    }
}

static void send_finished(const msg_job_finished_t *f)
{
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_job_finished(&b, f);
    link_send(MSG_JOB_FINISHED, &b);
    wbuf_free(&b);
}

void monitor_report_failed(uint32_t job_id, const char *reason)
{
    msg_job_finished_t f;
    memset(&f, 0, sizeof f);
    f.job_id = job_id;
    f.outcome = OUTCOME_FAILED;
    f.exit_code = -1;
    snprintf(f.reason, sizeof f.reason, "%s", reason);
    send_finished(&f);
    log_line_tag("ERROR", "Job %u Failed. Diagnosis: %s.", job_id, reason);
}

// Close the output file, delete the folder and free the slot.
static void release_job(wjob_t *j)
{
    if (j->out_fd >= 0)
        close(j->out_fd);
    job_dir_remove(j->dir);
    memset(j, 0, sizeof *j);
    j->out_fd = -1;
}

// Signal the job's whole process group (the job runs setpgid(0, 0)).
static void signal_job(const wjob_t *j, int sig)
{
    if (kill(-j->pid, sig) != 0)
        kill(j->pid, sig);
}

static uint64_t tv_ms(struct timeval tv)
{
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
}

// Peak resident memory in KB (ru_maxrss is KB on Linux, bytes on macOS).
static uint64_t maxrss_kb(const struct rusage *ru)
{
#ifdef __APPLE__
    return (uint64_t)ru->ru_maxrss / 1024u;
#else
    return (uint64_t)ru->ru_maxrss;
#endif
}

// The job's process has been reaped: report it and clean up.
static void finish_job(wjob_t *j, int status, const struct rusage *ru)
{
    send_new_output(j, 0);   // the rest of the output goes before JOB_FINISHED
    checkpoint_poll(j);      // so does a last checkpoint (e.g. saved on migrate's SIGTERM)

    msg_job_finished_t f;
    memset(&f, 0, sizeof f);
    f.job_id = j->job_id;
    f.exit_code = -1;
    f.cpu_ms = tv_ms(ru->ru_utime) + tv_ms(ru->ru_stime);
    f.peak_rss_kb = maxrss_kb(ru);
    if (j->telem.peak_rss_kb > f.peak_rss_kb)
        f.peak_rss_kb = j->telem.peak_rss_kb;
    diag_finish(j, status, &f);

    send_finished(&f);
    switch (f.outcome) {
    case OUTCOME_COMPLETED:
        log_line("Job %u COMPLETED (exit code 0, peak RAM %llu MB, CPU %.1f s, %llu bytes of output).",
                 j->job_id, (unsigned long long)(f.peak_rss_kb / 1024), (double)f.cpu_ms / 1000.0,
                 (unsigned long long)j->out_sent);
        break;
    case OUTCOME_FAILED:
        log_line_tag("ERROR", "Job %u Failed. Diagnosis: %s.", j->job_id, f.reason);
        break;
    default:   // cancelled, preempted or migrated: the worker did it on request
        log_line("Job %u %s (%s).", j->job_id, job_outcome_name((job_outcome_t)f.outcome), f.reason);
        break;
    }

    release_job(j);
}

/* Refresh the job's telemetry, and enforce -ram on resident memory. On
 * Linux RLIMIT_AS already caps it (resident <= address space), so this
 * only ever fires on macOS, which ignores RLIMIT_AS. */
static void sample_job(wjob_t *j)
{
    if (telemetry_read(j->pid, &j->telem) != 0)
        return;   // exiting right now; reaped on a later iteration
    if (j->telem.rss_kb > j->telem.peak_rss_kb)
        j->telem.peak_rss_kb = j->telem.rss_kb;

    if (j->kill_reason == WKILL_NONE && j->telem.rss_kb > (uint64_t)j->ram_mb * 1024) {
        j->kill_reason = WKILL_MEMORY;
        log_line("Job %u uses %llu MB of RAM, over its %u MB limit; killing it.", j->job_id,
                 (unsigned long long)(j->telem.rss_kb / 1024), j->ram_mb);
        signal_job(j, SIGKILL);
    }
}

void monitor_tick(uint64_t now)
{
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++) {
        wjob_t *j = &g_jobs[i];
        if (!j->used)
            continue;

        int status;
        struct rusage ru;
        pid_t r = wait4(j->pid, &status, WNOHANG, &ru);
        if (r == j->pid) {
            finish_job(j, status, &ru);
            continue;
        }
        if (r < 0 && errno == ECHILD) {
            // Someone else reaped it; nothing left to watch.
            monitor_report_failed(j->job_id, "Worker lost track of the job process");
            release_job(j);
            continue;
        }

        // Wall-clock deadline: reaped (and reported) on a later iteration.
        if (j->kill_reason == WKILL_NONE && now >= j->started_ms + (uint64_t)j->time_sec * 1000) {
            j->kill_reason = WKILL_TIMEOUT;
            log_line("Job %u passed its %us wall-clock limit; killing it.", j->job_id, j->time_sec);
            signal_job(j, SIGKILL);
        }

        // Migration grace period is over and the job is still there.
        if (j->sigkill_at_ms != 0 && now >= j->sigkill_at_ms) {
            j->sigkill_at_ms = 0;
            log_line("Job %u still running %d s after SIGTERM; sending SIGKILL.", j->job_id,
                     MIGRATE_GRACE_MS / 1000);
            signal_job(j, SIGKILL);
        }

        if (now >= j->next_poll_ms) {
            j->next_poll_ms = now + OUTPUT_POLL_MS;
            send_new_output(j, OUTPUT_PER_TICK);
            sample_job(j);
            checkpoint_poll(j);   // CHECKPOINT_POLL_MS is the same 500 ms
        }
    }
}

void monitor_kill_job(const msg_kill_job_t *k)
{
    wjob_t *j = jobs_find(k->job_id);
    if (!j) {
        // Usually it just finished and JOB_FINISHED is already on its way.
        log_line("Kill request for Job %u, which isn't running here; ignoring it.", k->job_id);
        return;
    }

    switch (k->reason) {
    case KILL_CANCEL:
    case KILL_PREEMPT:
        // Also overrides a migration in progress: no grace period any more.
        j->kill_reason = k->reason;
        j->sigkill_at_ms = 0;
        log_line("Job %u: SIGKILL (%s requested by the scheduler).", j->job_id,
                 kill_reason_name((kill_reason_t)k->reason));
        signal_job(j, SIGKILL);
        break;

    case KILL_MIGRATE:
        if (j->kill_reason != WKILL_NONE) {
            log_line("Job %u is already being stopped; ignoring the migrate request.", j->job_id);
            break;
        }
        j->kill_reason = WKILL_MIGRATE;
        j->sigkill_at_ms = now_ms() + MIGRATE_GRACE_MS;
        log_line("Job %u: SIGTERM for migration; SIGKILL in %d s if it's still running.",
                 j->job_id, MIGRATE_GRACE_MS / 1000);
        signal_job(j, SIGTERM);
        break;

    default:
        log_line("Kill request for Job %u with unknown reason %u; ignoring it.", j->job_id,
                 (unsigned)k->reason);
        break;
    }
}

void monitor_kill_all(const char *why)
{
    uint32_t n = jobs_count();
    if (n == 0)
        return;
    log_line("Killing %u running job%s (%s).", n, n == 1 ? "" : "s", why);

    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++) {
        wjob_t *j = &g_jobs[i];
        if (!j->used)
            continue;

        signal_job(j, SIGKILL);
        while (waitpid(j->pid, NULL, 0) < 0 && errno == EINTR)
            ;
        log_line("Job %u killed.", j->job_id);
        release_job(j);
    }
}
