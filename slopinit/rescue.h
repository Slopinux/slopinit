#ifndef SLOPINIT_RESCUE_H
#define SLOPINIT_RESCUE_H

#include "service.h"

/* 1 when the kernel command line in /proc/cmdline has the word `slop.rescue`. */
int rescue_requested(void);

/*
 * Run a root slopsh on the console's tty and wait for it, reaping every child while it
 * runs. On SIGINT or shell exit, stop every remaining process (SIGTERM, then
 * SIGKILL, bounded in time) and return. During cleanup let PID 1 service
 * any shutdown request, including a separate emergency key press.
 */
void rescue_run(void (*cleanup_tick)(void));

/*
 * If no login service works (service_login_lost), start one on each console of the kernel: `login root`,
 * which asks for root's password. Unlike the rescue shell above this needs no change of the kernel command
 * line, so it must not open a shell without one. When a login service works again, a rescue login
 * is not started again after its end. PID 1 calls this in every round of its main loop.
 */
void rescue_login_check(struct service_table *table, int *order, int *order_count);

#endif
