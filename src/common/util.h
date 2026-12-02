/*
 * util.h - Small helpers used by more than one program.
 */
#ifndef OSN_UTIL_H
#define OSN_UTIL_H

#include <stddef.h>
#include <stdint.h>

#include "protocol.h"

// Monotonic milliseconds. Use for timers, never for display.
uint64_t now_ms(void);

// 1 if s is 1..USERNAME_MAX chars of letters, digits, '_', '-', '.'.
int username_valid(const char *s);

// Strict decimal parse: whole string, no sign, no overflow. 0 ok, -1 bad.
int parse_u32(const char *s, uint32_t *out);
int parse_port(const char *s, uint16_t *out);   // 1..65535

/* Parse "-depends-on" text such as "1,2,g3" into dep_ref_t entries.
 * 0 ok, -1 on bad syntax, an id of 0, or more than max entries. */
int parse_depends(const char *s, dep_ref_t *out, uint32_t max, uint32_t *n_out);

// Pointer to the last path component ("./tests/hello" -> "hello").
const char *path_basename(const char *path);

#endif // OSN_UTIL_H
