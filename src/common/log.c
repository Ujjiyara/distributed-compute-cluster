#include "log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_tag[64] = "LOG";

void log_set_tag(const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&g_log_mu);
    va_start(ap, fmt);
    vsnprintf(g_tag, sizeof g_tag, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&g_log_mu);
}

// Caller holds g_log_mu.
static void log_emit(const char *tag, const char *fmt, va_list ap)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);

    char msg[2048];
    vsnprintf(msg, sizeof msg, fmt, ap);
    size_t n = strlen(msg);

    fprintf(stdout, "[%02d:%02d:%02d] [%s] %s%s", tm.tm_hour, tm.tm_min,
            tm.tm_sec, tag, msg, (n > 0 && msg[n - 1] == '\n') ? "" : "\n");
    fflush(stdout);
}

void log_line(const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&g_log_mu);
    va_start(ap, fmt);
    log_emit(g_tag, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&g_log_mu);
}

void log_line_tag(const char *tag, const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&g_log_mu);
    va_start(ap, fmt);
    log_emit(tag, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&g_log_mu);
}
