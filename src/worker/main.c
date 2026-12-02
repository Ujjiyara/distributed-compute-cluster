/*
 * main.c - Worker entry point: arguments, capacity clamping, signals and
 * the poll() loop over the scheduler connection and stdin (Sections 2B, 9).
 *
 *   ./worker [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB>
 *            [-gpu <num>] [-discovery-port <port>]
 *
 * Signals: Ctrl+C (SIGINT) drains, exactly like typing `drain`. SIGTERM
 * and SIGHUP (terminal closed) kill the running jobs and exit at once.
 */
#include <errno.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#include "log.h"
#include "util.h"
#include "worker.h"

worker_ctx_t g_worker;

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> "
            "[-gpu <num>] [-discovery-port <port>]\n", prog);
}

// Value after a flag, as a number. allow_zero is for -gpu.
static int flag_u32(int argc, char **argv, int *i, uint32_t *out, int allow_zero)
{
    if (*i + 1 >= argc || parse_u32(argv[*i + 1], out) != 0)
        return -1;
    if (!allow_zero && *out == 0)
        return -1;
    (*i)++;
    return 0;
}

static int parse_args(int argc, char **argv)
{
    int have_cores = 0, have_ram = 0;

    g_worker.discovery_port = DEFAULT_DISCOVERY_PORT;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];

        if (strcmp(a, "-cores") == 0) {
            if (flag_u32(argc, argv, &i, &g_worker.cores, 0) != 0) {
                fprintf(stderr, "worker: -cores needs a number of at least 1\n");
                return -1;
            }
            have_cores = 1;
        } else if (strcmp(a, "-ram") == 0) {
            if (flag_u32(argc, argv, &i, &g_worker.ram_mb, 0) != 0) {
                fprintf(stderr, "worker: -ram needs a number of MB, at least 1\n");
                return -1;
            }
            have_ram = 1;
        } else if (strcmp(a, "-gpu") == 0) {
            if (flag_u32(argc, argv, &i, &g_worker.gpu, 1) != 0) {
                fprintf(stderr, "worker: -gpu needs a number\n");
                return -1;
            }
        } else if (strcmp(a, "-discovery-port") == 0) {
            if (i + 1 >= argc || parse_port(argv[i + 1], &g_worker.discovery_port) != 0) {
                fprintf(stderr, "worker: -discovery-port needs a port (1-65535)\n");
                return -1;
            }
            i++;
        } else if (a[0] != '-' && !g_worker.have_fallback) {
            // Fallback scheduler address: <ip> <port>
            if (i + 1 >= argc || parse_port(argv[i + 1], &g_worker.fallback_port) != 0) {
                fprintf(stderr, "worker: the scheduler address needs both <ip> and <port>\n");
                return -1;
            }
            snprintf(g_worker.fallback_ip, sizeof g_worker.fallback_ip, "%s", a);
            g_worker.have_fallback = 1;
            i++;
        } else {
            fprintf(stderr, "worker: unexpected argument '%s'\n", a);
            return -1;
        }
    }

    if (!have_cores || !have_ram) {
        fprintf(stderr, "worker: -cores and -ram are required\n");
        return -1;
    }
    return 0;
}

// Physical memory in MB, or 0 if it can't be read.
static uint64_t physical_ram_mb(void)
{
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0)
        return (uint64_t)pages * (uint64_t)page_size / (1024 * 1024);

#ifdef __APPLE__
    uint64_t bytes = 0;
    size_t len = sizeof bytes;
    if (sysctlbyname("hw.memsize", &bytes, &len, NULL, 0) == 0)
        return bytes / (1024 * 1024);
#endif
    return 0;
}

// Never advertise more cores or RAM than this machine has. GPUs are a plain counter.
static void clamp_capacity(void)
{
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    g_worker.online_cores = cores > 0 ? cores : 1;

    if (g_worker.cores > (uint64_t)g_worker.online_cores) {
        log_line("WARNING: -cores %u is more than this machine has; clamping to %ld.",
                 g_worker.cores, g_worker.online_cores);
        g_worker.cores = (uint32_t)g_worker.online_cores;
    }

    uint64_t ram = physical_ram_mb();
    if (ram == 0) {
        log_line("WARNING: cannot read this machine's RAM; using -ram %u as given.",
                 g_worker.ram_mb);
    } else if (g_worker.ram_mb > ram) {
        log_line("WARNING: -ram %u MB is more than this machine has; clamping to %llu MB.",
                 g_worker.ram_mb, (unsigned long long)ram);
        g_worker.ram_mb = (uint32_t)ram;
    }
}

// As root, jobs run as UNPRIVILEGED_USER; without it they can't run safely at all.
static int check_root(void)
{
    g_worker.is_root = geteuid() == 0;
    if (!g_worker.is_root) {
        log_line("WARNING: not running as root. Jobs will run without privilege dropping "
                 "(no chown, no switch to '%s'). Run with sudo to enable it.",
                 UNPRIVILEGED_USER);
        return 0;
    }

    struct passwd *pw = getpwnam(UNPRIVILEGED_USER);
    if (!pw) {
        log_line("User '%s' does not exist, so jobs can't drop privileges. Exiting.",
                 UNPRIVILEGED_USER);
        return -1;
    }
    g_worker.job_uid = pw->pw_uid;
    g_worker.job_gid = pw->pw_gid;
    log_line("Running as root: jobs will run as '%s' (uid %d, gid %d).", UNPRIVILEGED_USER,
             (int)pw->pw_uid, (int)pw->pw_gid);
    return 0;
}

// Ends early when a signal arrives, so the caller can react to it.
static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

// ---- signals: the handlers only set flags; handle_signals() acts on them ----

static volatile sig_atomic_t g_got_sigint;   // Ctrl+C
static volatile sig_atomic_t g_got_quit;     // SIGTERM or SIGHUP: which one

static void on_signal(int sig)
{
    if (sig == SIGINT)
        g_got_sigint = 1;
    else
        g_got_quit = sig;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;   // no SA_RESTART: poll() and sleeps return so flags are seen at once
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    // Started in the background (./worker &): reading the terminal then
    // fails with EIO instead of stopping the whole worker.
    signal(SIGTTIN, SIG_IGN);
}

static void handle_signals(void)
{
    if (g_got_quit) {
        // Not a drain: the jobs die with the worker and the scheduler reruns them.
        log_line("Got %s: killing running jobs and exiting now.",
                 g_got_quit == SIGTERM ? "SIGTERM" : "SIGHUP");
        monitor_kill_all("worker shutting down");
        link_close();
        exit(1);
    }
    if (g_got_sigint) {
        g_got_sigint = 0;
        drain_start("Ctrl+C");
    }
}

// One message from the scheduler.
static void handle_message(const msg_t *m)
{
    switch (m->type) {
    case MSG_ASSIGN_JOB: {
        msg_assign_job_t a;
        if (msg_decode_assign_job(m, &a) != 0) {
            log_line("Scheduler sent a malformed ASSIGN_JOB; ignoring it.");
            break;
        }
        exec_start_job(&a);
        break;
    }
    case MSG_KILL_JOB: {
        msg_kill_job_t k;
        if (msg_decode_kill_job(m, &k) != 0) {
            log_line("Scheduler sent a malformed KILL_JOB; ignoring it.");
            break;
        }
        monitor_kill_job(&k);
        break;
    }
    case MSG_CHECKPOINT_RESTORE: {
        msg_checkpoint_t c;
        if (msg_decode_checkpoint(m, &c) != 0) {
            log_line("Scheduler sent a malformed CHECKPOINT_RESTORE; ignoring it.");
            break;
        }
        checkpoint_hold(&c);   // until the ASSIGN_JOB right behind it
        break;
    }
    default:
        log_line("Ignoring unexpected %s from the scheduler.", msg_type_name(m->type));
        break;
    }
}

// The scheduler socket is ready: flush queued output, read and handle messages.
static void service_scheduler(short revents)
{
    if ((revents & POLLOUT) && conn_flush(&g_worker.conn) < 0) {
        link_disconnect("send failed");
        return;
    }
    if (!(revents & (POLLIN | POLLHUP | POLLERR)))
        return;

    int rc = conn_read(&g_worker.conn);

    // Handle everything that arrived, even if the scheduler closed right after.
    for (;;) {
        msg_t m;
        int got = conn_next_msg(&g_worker.conn, &m);
        if (got == 0)
            break;
        if (got < 0) {
            link_disconnect("malformed message from the scheduler");
            return;
        }
        handle_message(&m);
        msg_free(&m);
        if (g_worker.conn.fd < 0)
            return;   // a handler dropped the connection
    }

    if (rc <= 0)
        link_disconnect(rc == 0 ? "closed by the scheduler" : "read error");
}

// Serve the scheduler and stdin until the connection drops (or a drain ends).
static void run_connected(void)
{
    while (g_worker.conn.fd >= 0) {
        struct pollfd pfd[2] = {
            { .fd = g_worker.conn.fd,
              .events = (short)(POLLIN | (conn_has_pending(&g_worker.conn) ? POLLOUT : 0)) },
            { .fd = STDIN_FILENO, .events = POLLIN },
        };
        nfds_t nfds = g_worker.stdin_open ? 2 : 1;

        int rc = poll(pfd, nfds, WORKER_POLL_MS);
        if (rc < 0 && errno != EINTR) {
            log_line("poll() failed: %s", strerror(errno));
            link_disconnect("poll failed");
            return;
        }
        if (rc > 0) {
            service_scheduler(pfd[0].revents);
            if (nfds == 2 && (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)))
                admin_read_stdin();
        }
        handle_signals();

        uint64_t now = now_ms();
        monitor_tick(now);
        link_heartbeat_tick(now);
        drain_tick(now);   // exits once a drain is done
    }
}

int main(int argc, char **argv)
{
    net_ignore_sigpipe();
    log_set_tag("WORKER");
    g_worker.conn.fd = -1;

    if (parse_args(argc, argv) != 0) {
        usage(argv[0]);
        return 1;
    }
    clamp_capacity();
    if (check_root() != 0)
        return 1;
    install_signals();
    cache_init();

    // At startup, no scheduler means there's nothing to do.
    if (link_connect() != 0) {
        log_line("Cannot reach a scheduler. Exiting.");
        return 1;
    }
    admin_init();

    for (;;) {
        run_connected();

        // The scheduler already gave these jobs up; a new id starts clean.
        monitor_kill_all("lost the scheduler");
        checkpoint_clear_held();

        // Run discovery again and register as a new worker. Keep trying,
        // so restarting the scheduler doesn't need the worker restarted too.
        for (;;) {
            handle_signals();
            if (g_worker.draining) {
                // No scheduler and no jobs: nothing left to finish.
                log_line("Drain complete (0 active jobs). Exiting gracefully.");
                return 0;
            }
            if (link_connect() == 0)
                break;
            log_line("Retrying in %d s.", RECONNECT_DELAY_MS / 1000);
            sleep_ms(RECONNECT_DELAY_MS);
        }
    }
}
