/* espcover - the album covers the ESP32 sends ($PIC, $COV; $IMG from older firmware; docs/architecture.md), decoded for the music screen.
 * Bluetooth music from the phone has no cover (the unit's module has AVRCP 1.3 only); the ESP32
 * gets it from Spotify (or a search) and sends the JPEG. Shown when its title matches the title
 * the phone reports over AVRCP. */
#ifndef ESPCOVER_H
#define ESPCOVER_H

#include <stdint.h>

int espcover_update(void);                                  /* decode what arrived; 1 = the cover on the screen changes */
const uint32_t *espcover_for(const char *title, uint32_t *tint);  /* PL_COVER² pixels or NULL */
int espcover_title_matches(const char *a, const char *b);   /* case-insensitive, ignores " - Remastered…" */

#endif
