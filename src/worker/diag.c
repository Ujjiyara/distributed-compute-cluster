/*
 * diag.c - Crash diagnosis (Section 5E): why a job ended, in plain words.
 *
 * If the worker killed the job itself (timeout, cancel, preemption,
 * migration) it already knows why and says that, not a signal number.
 * Otherwise the wait status tells: an exit code, or the signal that
 * killed it.
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include "worker.h"

typedef struct {
    int         sig;
    const char *name;
    const char *words;
} sig_desc_t;

static const sig_desc_t SIGNALS[] = {
    { SIGSEGV, "SIGSEGV", "Segmentation Fault" },
    { SIGFPE,  "SIGFPE",  "Floating Point Exception" },
    { SIGABRT, "SIGABRT", "Aborted" },
    { SIGBUS,  "SIGBUS",  "Bus Error" },
    { SIGILL,  "SIGILL",  "Illegal Instruction" },
    { SIGKILL, "SIGKILL", "Killed" },
    { SIGTERM, "SIGTERM", "Terminated" },
    { SIGINT,  "SIGINT",  "Interrupted" },
    { SIGQUIT, "SIGQUIT", "Quit" },
    { SIGHUP,  "SIGHUP",  "Hangup" },
    { SIGPIPE, "SIGPIPE", "Broken Pipe" },
    { SIGALRM, "SIGALRM", "Alarm Clock" },
    { SIGTRAP, "SIGTRAP", "Trace/Breakpoint Trap" },
    { SIGSYS,  "SIGSYS",  "Bad System Call" },
    { SIGXCPU, "SIGXCPU", "CPU Time Limit Exceeded" },
    { SIGXFSZ, "SIGXFSZ", "File Size Limit Exceeded" },
    { SIGUSR1, "SIGUSR1", "User Signal 1" },
    { SIGUSR2, "SIGUSR2", "User Signal 2" },
};

static void describe_signal(int sig, char *buf, size_t cap)
{
    for (size_t i = 0; i < sizeof SIGNALS / sizeof SIGNALS[0]; i++) {
        if (SIGNALS[i].sig == sig) {
            snprintf(buf, cap, "Terminated by signal %d (%s - %s)", sig, SIGNALS[i].name,
                     SIGNALS[i].words);
            return;
        }
    }
    snprintf(buf, cap, "Terminated by signal %d (%s)", sig, strsignal(sig));
}

static void describe_exit(int code, char *buf, size_t cap)
{
    switch (code) {
    case JOB_EXIT_EXEC_FAILED:
        snprintf(buf, cap, "Exited with code %d (command not found)", code);
        break;
    case JOB_EXIT_SETUP_FAILED:
        snprintf(buf, cap, "Exited with code %d (job could not be started; see its logs)", code);
        break;
    default:
        snprintf(buf, cap, "Exited with code %d", code);
        break;
    }
}

void diag_finish(const wjob_t *j, int status, msg_job_finished_t *f)
{
    int exited = WIFEXITED(status);
    int code = exited ? WEXITSTATUS(status) : -1;
    int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;

    f->exit_code = code;
    f->term_signal = sig;
    f->reason[0] = '\0';

    // Asked to move: however it ended (a job may exit cleanly after saving
    // its checkpoint on SIGTERM), it goes back to the queue.
    if (j->kill_reason == WKILL_MIGRATE) {
        f->outcome = OUTCOME_MIGRATED;
        snprintf(f->reason, sizeof f->reason, "Stopped for migration");
        return;
    }

    // Finished on its own, even if a kill was on its way.
    if (exited && code == 0) {
        f->outcome = OUTCOME_COMPLETED;
        return;
    }

    f->outcome = OUTCOME_FAILED;
    switch (j->kill_reason) {
    case WKILL_CANCEL:
        f->outcome = OUTCOME_CANCELLED;
        snprintf(f->reason, sizeof f->reason, "Cancelled by request");
        return;
    case WKILL_PREEMPT:
        f->outcome = OUTCOME_PREEMPTED;
        snprintf(f->reason, sizeof f->reason, "Preempted by a priority 1 job");
        return;
    case WKILL_TIMEOUT:
        snprintf(f->reason, sizeof f->reason, "Wall-clock timeout exceeded (%us limit)", j->time_sec);
        return;
    case WKILL_MEMORY:
        snprintf(f->reason, sizeof f->reason, "Memory limit exceeded (%u MB limit)", j->ram_mb);
        return;
    default:
        break;
    }

    /* RLIMIT_CPU got there before the wall-clock check: SIGXCPU, or the
     * kernel's SIGKILL at the hard limit. The spec wants one reason. */
    if (sig == SIGXCPU || (sig == SIGKILL && f->cpu_ms >= (uint64_t)j->time_sec * 1000)) {
        snprintf(f->reason, sizeof f->reason, "Wall-clock timeout exceeded (%us limit)", j->time_sec);
        return;
    }

    if (exited)
        describe_exit(code, f->reason, sizeof f->reason);
    else if (sig)
        describe_signal(sig, f->reason, sizeof f->reason);
    else
        snprintf(f->reason, sizeof f->reason, "Ended with unknown status %d", status);
}
