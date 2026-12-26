/*
 * autoiso - live auto ISO for Av, Tv, P and A-DEP, firmware 1.0.3. How it
 * works: autoiso.c. The highest ISO is set in the menu (POSITION_AUTOISO in
 * user_settings.txt).
 */
#ifndef AUTOISO_H
#define AUTOISO_H

/* The highest ISO it may use, as an ISO code (0x58 = 400, 0x60 = 800,
 * 0x68 = 1600, 0x6F = 3200); 0 = off. Read it here, set it with the
 * functions below. */
extern volatile int autoiso_max;

void autoiso_set_max(int code);         /* anything but the codes above: off */
void autoiso_step(int up);              /* one step up or down, for the menu */

/* Create the auto ISO task. Call once at start-up. */
void autoiso_init(void);

/* Call for every message from the MPU. Returns 1 if it was an answer to
 * this module; it must then not go to Canon's handler. */
int autoiso_on_message(const char *msg);

#endif
