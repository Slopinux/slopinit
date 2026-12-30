#ifndef SLOPINIT_RESCUE_H
#define SLOPINIT_RESCUE_H

/* 1 when the kernel command line in /proc/cmdline has the word `slop.rescue`. */
int rescue_requested(void);

/*
 * Run a root slopsh on the console's tty and wait for it, reaping every child while it
 * runs. On SIGINT or shell exit, stop every remaining process (SIGTERM, then
 * SIGKILL, bounded in time) and return. During cleanup let PID 1 service
 * any shutdown request, including a separate emergency key press.
 */
void rescue_run(void (*cleanup_tick)(void));

#endif
