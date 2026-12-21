/* carpop - what the car wants shown at once: parking sensors (BAP device 0x0A) and the car radio's traffic
 * announcement (device 0x31, 0x1A). Read from the vehicle block; answers in ui.pop. Devkit bap-functions.md §3, §4.
 * Not proven in the car: which group is the front, the unit of the distances (taken as cm), the announcement flag.
 * Tested on a made-up block by test/carpop_test.c. */
#ifndef CARPOP_H
#define CARPOP_H
int  carpop_tick(unsigned now_ms);       /* twice a second or faster; 1 = something visible changed */
void carpop_park_close(void);            /* the driver closed the parking picture */
void carpop_ta_stop(void);               /* the driver ends the announcement */
#endif
