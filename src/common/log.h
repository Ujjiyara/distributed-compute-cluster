/*
 * log.h - The single central logger (Section 7).
 *
 * Output:  [HH:MM:SS] [TAG] message
 *
 * Set the tag once at startup and again when it changes, e.g.
 *     log_set_tag("SCHEDULER");
 *     log_set_tag("WORKER");             // before registration
 *     log_set_tag("WORKER %u", my_id);   // after REGISTER_ACK
 *
 * Thread-safe. A trailing newline is added if the message has none.
 */
#ifndef OSN_LOG_H
#define OSN_LOG_H

#if defined(__GNUC__) || defined(__clang__)
#define OSN_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define OSN_PRINTF(f, a)
#endif

void log_set_tag(const char *fmt, ...) OSN_PRINTF(1, 2);
void log_line(const char *fmt, ...) OSN_PRINTF(1, 2);

// Same format, different tag for this one line, e.g. "ERROR".
void log_line_tag(const char *tag, const char *fmt, ...) OSN_PRINTF(2, 3);

#endif // OSN_LOG_H
