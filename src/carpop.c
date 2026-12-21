/* carpop - see carpop.h */
#include "carpop.h"
#include "audiosm.h"
#include "ui.h"
#include <string.h>

void plat_log(const char *fmt, ...);

#define P(x)  (0xA0 + (x))               /* block of device 0x0A */
#define R(x)  (0xCC + (x))               /* block of device 0x31 */

static int closed, ta_closed, last_note = -1;

int carpop_tick(unsigned now)
{
    unsigned char *m = audiosm_block();
    pop_t n;
    int k, want, sensors, changed;
    (void)now;
    memset(&n, 0, sizeof n);
    if (m && ui.car.docked) {
        asp_lock_bap();
        /* the car asks for the picture (0x14, second byte 1) and the system is ready (0x16 not 0) */
        want = m[P(0x12)] && m[P(0x10)] == 1 && m[P(0x21)] && m[P(0x20)];
        sensors = m[P(0x27)] ? m[P(0x25)] + m[P(0x26)] : 0;
        if (!want) closed = 0;
        n.park = want && !closed;
        if (n.park) {
            n.park_front = sensors == 8;
            for (k = 0; k < 4; k++) {
                n.rear[k]  = m[P(0x04)] ? m[P(0x00 + k)] : 0xFF;
                n.front[k] = m[P(0x0C)] && n.park_front ? m[P(0x08 + k)] : 0xFF;
            }
        }
        if (m[R(0x8AE)] && (m[R(0x896)] & 1)) {
            if (!ta_closed) {
                n.ta = 1;
                for (k = 0; k < 11; k++) {                  /* UTF-16; plain letters are enough for a station name */
                    unsigned c = m[R(0x898 + 2 * k)] | m[R(0x899 + 2 * k)] << 8;
                    if (!c) break;
                    n.ta_text[k] = c >= 32 && c < 127 ? (char)c : '?';
                }
            }
        } else ta_closed = 0;
        k = m[R(0x8B5)] ? m[R(0x8B4)] : 0;
        asp_unlock_bap();
        /* a note of the radio (CD missing, code wanted...): which number means what is not known, so only the log has it */
        if (k != last_note) { last_note = k; if (k) plat_log("car radio: note number %d", k); }
    }
    if (n.park != ui.pop.park) plat_log("parking picture %s", n.park ? "on" : "off");
    if (n.ta != ui.pop.ta) plat_log("traffic announcement %s", n.ta ? "on" : "off");
    changed = memcmp(&n, &ui.pop, sizeof n) != 0;
    ui.pop = n;
    return changed;
}

void carpop_park_close(void)
{
    unsigned char *m = audiosm_block();
    closed = 1;
    ui.pop.park = ui.pop.park_front = 0;
    memset(ui.pop.front, 0, sizeof ui.pop.front);
    memset(ui.pop.rear, 0, sizeof ui.pop.rear);
    if (!m) return;
    asp_lock_bap();
    m[P(0x15)] = 0; m[P(0x14)] = 0xFF; m[P(0x16)] = 1;      /* "not shown any more" (0x37e8c) */
    asp_unlock_bap();
    audiosm_notify(116);
    plat_log("parking picture closed by the driver");
}

void carpop_ta_stop(void)
{
    ta_closed = 1;
    ui.pop.ta = 0;
    memset(ui.pop.ta_text, 0, sizeof ui.pop.ta_text);
    if (audiosm_block()) audiosm_notify(121);
    plat_log("traffic announcement: stop asked");
}
