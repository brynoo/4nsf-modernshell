/* radiosrc - see radiosrc.h */
#include "radiosrc.h"
#include <string.h>

#define UNIT 0x0F
static struct { int src, hold, away, was_playing, tries; unsigned since; } s = { -1, 0, 0, 0, 0, 0 };

void radiosrc_reset(void) { memset(&s, 0, sizeof s); s.src = -1; }
int radiosrc_hold(void) { return s.hold; }
int radiosrc_away(void) { return s.away; }

int radiosrc_tick(const radiosrc_in_t *in, unsigned now)
{
    int act = 0;
    if (!in->ready || in->src < 0) {                 /* not in the car, radio off: play as asked, hold nothing */
        s.src = -1; s.hold = s.away = 0; s.was_playing = in->playing;
        return 0;
    }
    if (in->src != s.src) {
        int was = s.src;
        if (in->busy) return 0;                      /* a call switches the source by itself: look again afterwards */
        s.src = in->src;
        s.since = now; s.tries = 0;
        if (in->src == UNIT) {
            s.hold = 1; s.away = 0;
            if (!in->playing) act |= RS_START;
        } else {
            s.hold = 0;
            if (was == UNIT) { s.away = 1; if (in->playing) act |= RS_PAUSE; s.was_playing = 1; return act; }
        }
    }
    if (s.away && in->playing && !s.was_playing) s.away = 0;        /* started again by the driver */
    s.was_playing = in->playing;
    if (in->src == UNIT && in->ch != 4 && !in->busy) {
        if (now - s.since >= 2000 && s.tries < 5) { s.since = now; s.tries++; act |= RS_AGAIN; }
    } else { s.since = now; if (in->ch == 4) s.tries = 0; }
    return act;
}
