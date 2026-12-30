#ifndef SLOPINIT_LOGFWD_H
#define SLOPINIT_LOGFWD_H

#include <stddef.h>
#include <sys/types.h>

/* Bounded, non-blocking journal forwarder. It never blocks PID 1. */
void logfwd_init(void);
void logfwd_record(const char *service, int pid, const char *stream,
                   const char *data, size_t len);
/* Adds optional uid=/gid= header fields unless both are root (0). */
void logfwd_record_identity(const char *service, int pid, const char *stream,
                            uid_t uid, gid_t gid, const char *data, size_t len);
void logfwd_flush(void);

/*
 * Has the logger room for the next line of the service? 0 if its buffer is full: leave the output in the pipe, so
 * that the service waits. If the logger has taken nothing at all for LOGFWD_PATIENCE_MS, because it is dead,
 * hangs or is busy with something else, this is 1 again: what does not fit is then dropped, first
 * the middle of what waits. The caller must also not let one service wait longer than that (supervise.c).
 */
#define LOGFWD_PATIENCE_MS 2000U
int logfwd_room(const char *service);

/* How many bytes of the service wait for the logger. */
size_t logfwd_queued(const char *service);

/* The connection to the logger if records wait for it: poll it for POLLOUT. Else -1. */
int logfwd_waiting_fd(void);

/* The process of the logger, or -1 without a connection. */
pid_t logfwd_logger_pid(void);

/* Format to the console and the journal as the "slopinit" service. While the console belongs to an
 * interactive service, the lines go only to the journal. */
void slop_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
void slop_log_console(int enabled);

#endif
