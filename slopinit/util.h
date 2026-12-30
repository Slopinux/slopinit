#ifndef SLOPINIT_UTIL_H
#define SLOPINIT_UTIL_H

#include <stddef.h>

typedef unsigned long long slop_u64;

/* Monotonic milliseconds for deadlines and restart timers. */
slop_u64 slop_now_ms(void);

/* Best-effort console copy, with one shared wait budget for PID 1 and services. */
void slop_console_write(const char *data, size_t len);

/* Wall-clock nanoseconds for journal timestamps. */
slop_u64 slop_realtime_ns(void);

/* Parse unsigned decimal digits; returns 0 on success, -1 on empty/overflow. */
int slop_parse_uint(const char *text, unsigned int *value);

/* Service names are 1..63 bytes of [A-Za-z0-9_-]. */
int slop_valid_name(const char *name);

/* A wait status in words: "status 3" or "killed by signal 9". */
#define SLOP_EXIT_TEXT_MAX 32
const char *slop_exit_text(char text[SLOP_EXIT_TEXT_MAX], int status);

/* Create an absolute directory path and its parents; EEXIST is success. */
int slop_mkdir_p(const char *path);

/*
 * Open the tty behind the console, for an interactive unit or the rescue shell.
 * Linux never makes /dev/console itself a controlling terminal (it is opened as if
 * O_NOCTTY), so this opens the active console device named in
 * /sys/class/tty/console/active (the last entry is the primary one, e.g. "ttyS0").
 * Falls back to /dev/console, which works without job-control signals. Returns the
 * descriptor, or -1 with errno set.
 */
int slop_open_console_tty(void);

#endif
