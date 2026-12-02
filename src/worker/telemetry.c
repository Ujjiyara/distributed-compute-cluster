/*
 * telemetry.c - How much memory and CPU a running job really uses (5D).
 *
 * getrusage(RUSAGE_CHILDREN) only covers children that already exited,
 * so a running job's numbers come from the OS: /proc/<pid>/stat and
 * /proc/<pid>/statm on Linux, proc_pidinfo() on macOS.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "worker.h"

#ifdef __APPLE__

#include <libproc.h>
#include <mach/mach_time.h>

int telemetry_read(pid_t pid, job_telemetry_t *t)
{
    struct proc_taskinfo ti;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, (int)sizeof ti) != (int)sizeof ti)
        return -1;

    // CPU times are Mach ticks: nanoseconds on Intel, not on Apple Silicon.
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0)
        mach_timebase_info(&tb);
    uint64_t ticks = ti.pti_total_user + ti.pti_total_system;

    t->rss_kb = ti.pti_resident_size / 1024;
    t->page_faults = (uint32_t)ti.pti_faults;
    t->cpu_ms = ticks * tb.numer / tb.denom / 1000000u;
    return 0;
}

#else  // Linux

#include <fcntl.h>

// Read a small /proc file into buf as a string. 0 ok, -1 if it's gone.
static int read_proc(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    return 0;
}

int telemetry_read(pid_t pid, job_telemetry_t *t)
{
    char path[64], buf[1024];

    // /proc/<pid>/stat: the command name is in parentheses and may itself
    // contain spaces or ')', so parse from the last ')'. After it come
    // state ppid pgrp session tty_nr tpgid flags minflt cminflt majflt
    // cmajflt utime stime (fields 3-15).
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    if (read_proc(path, buf, sizeof buf) != 0)
        return -1;
    const char *p = strrchr(buf, ')');
    unsigned long long minflt, majflt, utime, stime;
    if (!p || sscanf(p + 1, " %*c %*d %*d %*d %*d %*d %*u %llu %*u %llu %*u %llu %llu",
                     &minflt, &majflt, &utime, &stime) != 4)
        return -1;

    // /proc/<pid>/statm: sizes in pages; the second one is resident memory.
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    if (read_proc(path, buf, sizeof buf) != 0)
        return -1;
    unsigned long long size, resident;
    if (sscanf(buf, "%llu %llu", &size, &resident) != 2)
        return -1;

    long ticks_per_sec = sysconf(_SC_CLK_TCK);
    long page_size = sysconf(_SC_PAGESIZE);
    if (ticks_per_sec <= 0 || page_size <= 0)
        return -1;

    t->rss_kb = resident * (unsigned long long)page_size / 1024;
    t->page_faults = minflt + majflt;
    t->cpu_ms = (utime + stime) * 1000 / (unsigned long long)ticks_per_sec;
    return 0;
}

#endif
