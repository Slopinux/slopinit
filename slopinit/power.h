#ifndef SLOPINIT_POWER_H
#define SLOPINIT_POWER_H

#define POWER_DEVICES 8

/*
 * The power button of the computer, and a power key of a keyboard: the kernel reports both at
 * /dev/input/event*. If one was pressed, send PID 1 SIGTERM, which is a clean poweroff, and return 1. So the
 * button does all that SIGTERM does. PID 1 calls this in its main loop and in every wait that a shutdown can end.
 * It also opens the devices, of which a new one can appear at any time.
 */
int power_button(void);

/* Copy the open devices into fds, at most POWER_DEVICES, to poll them; returns how many. */
int power_fds(int *fds);

#endif
