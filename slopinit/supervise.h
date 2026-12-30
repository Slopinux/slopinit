#ifndef SLOPINIT_SUPERVISE_H
#define SLOPINIT_SUPERVISE_H

#include "service.h"

/* Start a unit. With wait_ready, a oneshot is waited for and a notify unit is
 * waited for READY=1 before returning. */
int supervise_start(struct service_table *table, struct service *svc,
                    int wait_ready);

/* Start a unit by index, first starting its required units recursively. */
int supervise_start_unit(struct service_table *table, int index,
                         int with_requires);

/* How supervise_start_unit_with starts one unit's process (supervise_start in PID 1). */
typedef int (*supervise_start_fn)(struct service_table *table, struct service *svc,
                                  int wait_ready);

/* supervise_start_unit with START in place of supervise_start. The host unit test
 * uses it to walk the required-unit recursion without forking (#59). */
int supervise_start_unit_with(struct service_table *table, int index,
                              int with_requires, supervise_start_fn start);

/* Start every enabled unit in the supplied topological order. Returns the number of
 * units that could not start. */
int supervise_start_enabled(struct service_table *table, const int *order,
                            int count);

/* Request SIGTERM, wait up to stop_timeout, then SIGKILL. Returns 0 when the process
 * is gone. The caller is responsible for dependent units. */
int supervise_stop(struct service_table *table, struct service *svc);

/* Stop a unit and every unit that requires it, in reverse dependency order. */
int supervise_stop_unit(struct service_table *table, int index);

/* Stop a unit as above and start it again, and then the units that were stopped for it, in ORDER.
 * Returns -1 if one of them does not start; *failed is its index then. */
int supervise_restart_unit(struct service_table *table, int index, const int *order,
                           int count, int *failed);

/* Stop all units in reverse order, servicing shutdown signals during waits. */
void supervise_stop_all(struct service_table *table, const int *order, int count,
                        void (*shutdown_tick)(void));

/* Reap every child and update known units; unknown children are orphans. */
void supervise_reap(struct service_table *table, int shutting_down);

/* Read both output pipes of a unit as far as the logger has room. When there is none, the unit is `blocked`:
 * do not poll its pipes then. When the process has ended and all is read, close them. */
void supervise_read(struct service *svc);

/* Go on with the units that are blocked, if there is room again. */
void supervise_read_blocked(struct service_table *table);

/* Read the rest at once, also if the logger has no room and something gets lost, and close the pipes. */
void supervise_close_output(struct service *svc);

/* The pause before a restart after ATTEMPTS runs in a row that ended too soon. */
unsigned int supervise_restart_pause(unsigned int delay_ms, unsigned int attempts);

/* The unit is no longer to be started when what it requires has ended well. */
void supervise_cancel_waiting(struct service *svc);

/* Start units whose restart timer expired. */
void supervise_timers(struct service_table *table, int shutting_down);

/* True when the unit completed successfully or is running (for requires). */
int supervise_satisfies(const struct service *svc);

/* Read a readiness message from a notify unit's socket; sets it RUNNING on READY=1.
 * Returns 1 when the unit became ready, 0 otherwise. */
int supervise_notify_event(struct service *svc);
int supervise_notify_fd(const struct service *svc);

/* Stop every active unit that requires NAME (transitively and deepest first) and
 * mark it failed. Used when a required unit fails after starting. */
void supervise_fail_dependents(struct service_table *table, const char *name);

#endif
