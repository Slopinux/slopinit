#ifndef SLOPINIT_CAD_H
#define SLOPINIT_CAD_H

/* Preserve access to evdev before the sync child detaches /dev. */
void cad_watch_keys(void);
int cad_keys_released(void);

#endif
