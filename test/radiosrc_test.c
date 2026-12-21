/* radiosrc_test - the driver changes the source on the radio */
#include <stdio.h>
#include "radiosrc.h"
static int bad, n;
#define CHECK(c) do { n++; if (!(c)) { bad++; printf("  FAILED line %d: %s\n", __LINE__, #c); } } while (0)
static int T(int src, int ch, int ready, int playing, int busy, unsigned t) { radiosrc_in_t i = { src, ch, ready, playing, busy }; return radiosrc_tick(&i, t); }
int main(void)
{
    /* on the bench: no radio */
    CHECK(T(-1, -1, 0, 1, 0, 0) == 0 && !radiosrc_hold() && !radiosrc_away());
    /* FM, then the driver picks the unit: start, hold, ask again while no channel comes, stop after 5 */
    CHECK(T(1, 0xFF, 1, 0, 0, 1000) == 0 && !radiosrc_hold());
    CHECK(T(15, 0xFF, 1, 0, 0, 2000) == RS_START && radiosrc_hold());
    CHECK(T(15, 0xFF, 1, 1, 0, 2500) == 0);
    CHECK(T(15, 0xFF, 1, 1, 0, 4000) == RS_AGAIN);
    CHECK(T(15, 4, 1, 1, 0, 4500) == 0);
    /* paused on the unit: the claim stays */
    CHECK(T(15, 4, 1, 0, 0, 5000) == 0 && radiosrc_hold());
    CHECK(T(15, 8, 1, 1, 1, 60000) == 0);                           /* announcement: channel 8 is fine */
    { int k, again = 0; for (k = 0; k < 60; k++) again += T(15, 0xFF, 1, 1, 0, 61000 + k * 500) == RS_AGAIN; CHECK(again == 5); }
    /* back to FM: pause, and the phone that still says "playing" does not take the radio back */
    CHECK(T(1, 0xFF, 1, 1, 0, 100000) == RS_PAUSE && !radiosrc_hold() && radiosrc_away());
    CHECK(T(1, 0xFF, 1, 1, 0, 100500) == 0 && radiosrc_away());
    CHECK(T(1, 0xFF, 1, 0, 0, 101000) == 0 && radiosrc_away());
    /* the driver presses play on the unit: claim again; the radio follows, nothing is started twice */
    CHECK(T(1, 0xFF, 1, 1, 0, 102000) == 0 && !radiosrc_away());
    CHECK(T(15, 4, 1, 1, 0, 102500) == 0 && radiosrc_hold());
    /* a call from FM: the radio goes to us and back, no music */
    radiosrc_reset();
    CHECK(T(1, 0xFF, 1, 0, 0, 0) == 0);
    CHECK(T(15, 9, 1, 0, 1, 500) == 0 && T(1, 0xFF, 1, 0, 0, 900) == 0 && !radiosrc_hold() && !radiosrc_away());
    /* the unit is already chosen when it starts */
    radiosrc_reset();
    CHECK(T(15, 0xFF, 1, 0, 0, 0) == RS_START);
    printf("radiosrc_test: %d checks, %d failed\n", n, bad);
    return bad != 0;
}
