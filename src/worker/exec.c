/*
 * exec.c - Starting jobs (Sections 5A, 5B).
 *
 * For each ASSIGN_JOB the worker forks. Before execvp() (never system())
 * the child does the spec's five steps in order:
 *   1. its own folder /tmp/osn_job_<id> (program copied in, chowned)
 *   2. drop privileges to UNPRIVILEGED_USER (only when root)
 *   3. RLIMIT_CPU   4. RLIMIT_AS   5. RLIMIT_NPROC
 * stdout and stderr go to output.log in that folder. If any step fails
 * the job doesn't run. From then on monitor.c watches it until reaped.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "log.h"
#include "util.h"
#include "worker.h"

wjob_t g_jobs[MAX_JOBS_PER_WORKER];

wjob_t *jobs_find(uint32_t job_id)
{
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++) {
        if (g_jobs[i].used && g_jobs[i].job_id == job_id)
            return &g_jobs[i];
    }
    return NULL;
}

uint32_t jobs_count(void)
{
    uint32_t n = 0;
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++)
        n += g_jobs[i].used ? 1 : 0;
    return n;
}

static wjob_t *free_slot(void)
{
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++) {
        if (!g_jobs[i].used)
            return &g_jobs[i];
    }
    return NULL;
}

// "You already have it", but the cached file is gone: ask for the whole file.
static void send_cache_miss(const msg_assign_job_t *a)
{
    msg_cache_miss_t miss;
    memset(&miss, 0, sizeof miss);
    miss.job_id = a->job_id;
    snprintf(miss.hash, sizeof miss.hash, "%s", a->hash);

    wbuf_t b;
    wbuf_init(&b);
    msg_encode_cache_miss(&b, &miss);
    link_send(MSG_CACHE_MISS, &b);
    wbuf_free(&b);

    log_line("Job %u: %s (sha %.12s...) is not in the cache; asking for the file.", a->job_id,
             a->name, a->hash);
}

static void send_started(const wjob_t *j)
{
    msg_job_started_t s = { .job_id = j->job_id, .pid = (int32_t)j->pid };
    wbuf_t b;
    wbuf_init(&b);
    msg_encode_job_started(&b, &s);
    link_send(MSG_JOB_STARTED, &b);
    wbuf_free(&b);
}

// ---- in the child ----

// Write a file in the job folder (program or restored checkpoint). 0 ok, -1 on error.
static int write_file(const char *name, const uint8_t *data, uint32_t len, mode_t mode)
{
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        return -1;
    int rc = net_write_all(fd, data, len);
    if (close(fd) != 0)
        rc = -1;
    return rc;
}

/* Copy the cached program into the job folder. A copy, not a link: the
 * folder is handed to the job's user, who must not be able to change the
 * cached file that later jobs run. 0 ok, -1 on error. */
static int copy_program(const char *src, const char *dst)
{
    static char buf[64 * 1024];
    int in = open(src, O_RDONLY);
    if (in < 0)
        return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) {
        close(in);
        return -1;
    }

    int rc = 0;
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        if (net_write_all(out, buf, (size_t)n) != 0) {
            rc = -1;
            break;
        }
    }
    if (n < 0)
        rc = -1;
    close(in);
    if (close(out) != 0)
        rc = -1;
    return rc;
}

// Give a folder and everything in it to the job's user. Symlinks aren't followed.
static int chown_tree(const char *path)
{
    if (lchown(path, g_worker.job_uid, g_worker.job_gid) != 0)
        return -1;

    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode))
        return 0;

    DIR *d = opendir(path);
    if (!d)
        return -1;
    int rc = 0;
    struct dirent *e;
    while (rc == 0 && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char child[MAX_PATH_LEN];
        if (snprintf(child, sizeof child, "%s/%s", path, e->d_name) >= (int)sizeof child)
            rc = -1;
        else
            rc = chown_tree(child);
    }
    closedir(d);
    return rc;
}

// Become UNPRIVILEGED_USER for good: groups first, then gid, then uid.
static int drop_privileges(void)
{
    if (setgroups(0, NULL) != 0) {
        fprintf(stderr, "worker: setgroups() failed: %s\n", strerror(errno));
        return -1;
    }
    if (setgid(g_worker.job_gid) != 0) {
        fprintf(stderr, "worker: setgid(%d) failed: %s\n", (int)g_worker.job_gid, strerror(errno));
        return -1;
    }
    if (setuid(g_worker.job_uid) != 0) {
        fprintf(stderr, "worker: setuid(%d) failed: %s\n", (int)g_worker.job_uid, strerror(errno));
        return -1;
    }
    // Getting root back must be impossible now.
    if (setuid(0) == 0 || geteuid() != g_worker.job_uid || getegid() != g_worker.job_gid) {
        fprintf(stderr, "worker: privileges were not fully dropped\n");
        return -1;
    }
    return 0;
}

/* setrlimit() that never asks for more than the current hard limit, since
 * only root may raise it. 0 ok, -1 failed (reason written to output.log). */
static int set_limit(int resource, const char *name, rlim_t soft, rlim_t hard)
{
    struct rlimit cur;
    if (getrlimit(resource, &cur) == 0 && cur.rlim_max != RLIM_INFINITY && hard > cur.rlim_max)
        hard = cur.rlim_max;
    if (soft > hard)
        soft = hard;

    struct rlimit rl = { .rlim_cur = soft, .rlim_max = hard };
    if (setrlimit(resource, &rl) == 0)
        return 0;
    fprintf(stderr, "worker: setrlimit(%s) failed: %s\n", name, strerror(errno));
    return -1;
}

// Steps 3-5: CPU time, address space, process count.
static int apply_limits(const msg_assign_job_t *a)
{
    // 3. CPU seconds. The soft limit sends SIGXCPU; the hard one, a second
    //    later, SIGKILLs a job that ignores it. Wall-clock time is enforced
    //    separately in monitor.c.
    if (set_limit(RLIMIT_CPU, "RLIMIT_CPU", a->time_sec, (rlim_t)a->time_sec + 1) != 0)
        return -1;

    // 4. Address space = -ram.
    rlim_t bytes = (rlim_t)a->ram_mb * 1024 * 1024;
    if (set_limit(RLIMIT_AS, "RLIMIT_AS", bytes, bytes) != 0) {
#ifndef __APPLE__
        return -1;   // macOS ignores RLIMIT_AS anyway and watches resident memory instead
#endif
    }

    // 5. Fork bombs. Counted per user, so all jobs share this budget.
    if (set_limit(RLIMIT_NPROC, "RLIMIT_NPROC", JOB_NPROC_LIMIT, JOB_NPROC_LIMIT) != 0)
        return -1;
    return 0;
}

// Runs in the forked child and never returns.
static void child_run(const msg_assign_job_t *a, const char *name, const char *dir,
                      const char *cached, const ckpt_restore_t *restore, pid_t worker_pid)
{
    // Own process group, so the job can be killed as a whole and Ctrl+C
    // on the worker's terminal (which means "drain") doesn't reach it.
    setpgid(0, 0);

    // Ignored signals survive execvp(), and the worker's handlers would run
    // here until then: give the job the defaults.
    signal(SIGPIPE, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    umask(022);

    // 1. Own working directory
    if (mkdir(dir, 0755) != 0 || chdir(dir) != 0) {
        fprintf(stderr, "[WORKER] Job %u: cannot create %s: %s\n", a->job_id, dir, strerror(errno));
        _exit(JOB_EXIT_SETUP_FAILED);
    }

    // Output capture: everything the job prints goes to output.log, and it
    // can't read the worker's stdin (that's for admin commands).
    int out = open(JOB_OUTPUT_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int in = open("/dev/null", O_RDONLY);
    if (out < 0 || in < 0 || dup2(in, STDIN_FILENO) < 0 ||
        dup2(out, STDOUT_FILENO) < 0 || dup2(out, STDERR_FILENO) < 0) {
        fprintf(stderr, "[WORKER] Job %u: cannot set up output.log: %s\n", a->job_id, strerror(errno));
        _exit(JOB_EXIT_SETUP_FAILED);
    }
    if (out > STDERR_FILENO)
        close(out);
    if (in > STDERR_FILENO)
        close(in);

    // Checkpoint folder for OSN_CHECKPOINT_DIR, holding the saved state if
    // the job is resuming somewhere new (no shared filesystem needed).
    char ckpt_dir[MAX_PATH_LEN];
    snprintf(ckpt_dir, sizeof ckpt_dir, "%s/%s", dir, JOB_CHECKPOINT_SUBDIR);
    if (mkdir(JOB_CHECKPOINT_SUBDIR, 0755) != 0 || setenv(CHECKPOINT_DIR_ENV, ckpt_dir, 1) != 0 ||
        (restore && write_file(JOB_CHECKPOINT_SUBDIR "/" CHECKPOINT_FILE, restore->data,
                               restore->len, 0644) != 0)) {
        fprintf(stderr, "worker: cannot set up %s: %s\n", ckpt_dir, strerror(errno));
        _exit(JOB_EXIT_SETUP_FAILED);
    }

    // A transferred program gets a copy in the job folder (from the cache,
    // or straight from the message if it couldn't be cached). PATH
    // commands don't: execvp() finds them by name.
    char local[MAX_NAME_LEN + 2];
    const char *prog = name;
    if (a->bin_mode != BIN_PATH) {
        int rc = cached[0] ? copy_program(cached, name)
                           : write_file(name, a->data, a->data_len, 0755);
        if (rc != 0) {
            fprintf(stderr, "worker: cannot put %s in %s: %s\n", name, dir, strerror(errno));
            _exit(JOB_EXIT_SETUP_FAILED);
        }
        snprintf(local, sizeof local, "./%s", name);
        prog = local;
    }

    // Still step 1: the job's user must be able to use its own folder.
    if (g_worker.is_root && chown_tree(dir) != 0) {
        fprintf(stderr, "worker: cannot chown %s to %s: %s\n", dir, UNPRIVILEGED_USER, strerror(errno));
        _exit(JOB_EXIT_SETUP_FAILED);
    }

    // 2. Drop privileges. If that fails the job must not run at all.
    if (g_worker.is_root && drop_privileges() != 0)
        _exit(JOB_EXIT_SETUP_FAILED);

#ifdef __linux__
    /* Die with the worker, even if it is SIGKILLed, so a job never keeps
     * running after the scheduler has rerun it elsewhere. Set after the
     * uid switch, which clears it. If the worker is already gone, stop. */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != worker_pid)
        _exit(JOB_EXIT_SETUP_FAILED);
#else
    (void)worker_pid;   // macOS has no equivalent; SIGTERM/SIGHUP still kill jobs
#endif

    // 3-5. Resource limits
    if (apply_limits(a) != 0)
        _exit(JOB_EXIT_SETUP_FAILED);

    char *argv[] = { (char *)name, NULL };
    execvp(prog, argv);

    // Only reached if the program couldn't be started. This lands in output.log.
    fprintf(stderr, "%s: %s\n", name, strerror(errno));
    _exit(JOB_EXIT_EXEC_FAILED);
}

// ---- in the worker ----

void exec_start_job(const msg_assign_job_t *a)
{
    if (jobs_find(a->job_id)) {
        log_line("Job %u is already running here; ignoring the second ASSIGN_JOB.", a->job_id);
        return;
    }

    // The scheduler sends only a file name, but never trust it as a path.
    const char *name = a->name;
    if (name[0] == '\0' || strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        name = "job_program";

    // "Already cached": find it, or report a miss (not a failed attempt).
    char cached[MAX_PATH_LEN] = "";
    if (a->bin_mode == BIN_CACHED && cache_lookup(a->hash, cached, sizeof cached) != 0) {
        send_cache_miss(a);
        return;
    }

    log_line("Job %u ASSIGNED, forking...", a->job_id);
    if (g_worker.draining)
        log_line("Job %u was sent before the scheduler saw the drain; running it first.", a->job_id);

    wjob_t *j = free_slot();
    if (!j) {
        monitor_report_failed(a->job_id, "Worker has no free job slot");
        return;
    }

    if (a->bin_mode == BIN_CACHED) {
        log_line("Job %u: running cached %s (sha %.12s...).", a->job_id, name, a->hash);
    } else if (a->bin_mode == BIN_FILE) {
        int rc = cache_store(name, a->hash, a->data, a->data_len, cached, sizeof cached);
        if (rc == 1)
            log_line("Job %u: received %s (%u bytes), stored in the cache (sha %.12s...).",
                     a->job_id, name, a->data_len, a->hash);
        else if (rc == 0)
            log_line("Job %u: received %s, already in the cache (sha %.12s...).", a->job_id,
                     name, a->hash);
        else
            cached[0] = '\0';
    }

    char dir[sizeof j->dir];
    snprintf(dir, sizeof dir, "%s%u", JOB_DIR_PREFIX, a->job_id);
    job_dir_remove(dir);   // leftover from an earlier attempt on this worker

    // Resuming? The scheduler sent the saved checkpoint just before this.
    ckpt_restore_t *restore = checkpoint_take(a->job_id);
    if (restore)
        log_line("Job %u: resuming from checkpoint #%u (%u bytes).", a->job_id, restore->seq,
                 restore->len);

    pid_t worker_pid = getpid();
    fflush(NULL);          // the child must not inherit half-written stdio buffers
    pid_t pid = fork();
    if (pid < 0) {
        char reason[MAX_TEXT_LEN];
        snprintf(reason, sizeof reason, "fork() failed: %s", strerror(errno));
        checkpoint_free(restore);
        monitor_report_failed(a->job_id, reason);
        return;
    }
    if (pid == 0)
        child_run(a, name, dir, cached, restore, worker_pid);

    // Also set the group here, so kill(-pid) works even before the child runs.
    setpgid(pid, pid);

    memset(j, 0, sizeof *j);
    j->used = 1;
    j->job_id = a->job_id;
    j->pid = pid;
    j->time_sec = a->time_sec;
    j->ram_mb = a->ram_mb;
    j->started_ms = now_ms();
    snprintf(j->dir, sizeof j->dir, "%s", dir);
    j->out_fd = -1;
    j->next_poll_ms = j->started_ms + OUTPUT_POLL_MS;
    j->telem.job_id = a->job_id;
    checkpoint_job_started(j, restore);
    checkpoint_free(restore);   // the child has its own copy

    // Started from a cached program: most recently used, and safe from eviction.
    if (cached[0]) {
        cache_mark_used(cached);
        snprintf(j->bin_hash, sizeof j->bin_hash, "%s", a->hash);
    }

    send_started(j);
    log_line("Job %u RUNNING (pid %d): %s%s", j->job_id, (int)pid,
             a->bin_mode == BIN_FILE ? "./" : "", name);
}
