/* carradio - see carradio.h. Offsets: block of BAP device 0x31 at 0xCC, control block at 0x6060. */
#include "carradio.h"
#include "audiosm.h"
#include <stdio.h>
#include <string.h>

void plat_log(const char *fmt, ...);

#define B(x)      (0xCC + (x))
#define SRC       B(0x08)
#define SRC_POS   B(0x09)
#define SRC_OK    B(0x0C)
#define LINES     B(0x6C)                /* 3 x 33 UTF-16 */
#define LINES_OK  B(0x138)
#define STATIONS  B(0x500)               /* 12 x { u16 pos, u8, u8, wchar[33], u8 } */
#define ST_OK     B(0x860)
#define WIN       B(0x86C)               /* list window: u16 start, u8 shift, u8 forward, u16 elements, u8 */
#define CMD       B(0x87C)               /* u8 command, u16 position at +2, u8 pending at +6 */
#define SOURCES   B(0x8C4)
#define RTEXT     B(0xEDC)
#define RTEXT_OK  B(0x105E)
#define L_STATE   0x6060                 /* u16: list machine (0x357f8) */
#define R_STATE   0x60D0                 /* u16: remote-control machine (0x35ab4) */
#define R_LAST    0x60D8                 /* u8 */

carradio_t car_radio;
static unsigned cmd_ms, list_ms;
static int list_tries, list_src;

static unsigned u16(const unsigned char *p) { return p[0] | p[1] << 8; }
static void put16(unsigned char *p, unsigned v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }

static void text16(char *out, int size, const unsigned char *p, int max)     /* UTF-16 -> UTF-8, spaces at the ends off */
{
    int o = 0, k;
    for (k = 0; k < max && o + 4 < size; k++, p += 2) {
        unsigned c = u16(p);
        if (!c) break;
        if (c < 32 || (c == ' ' && !o)) continue;
        if (c >= 0xD800 && c < 0xE000) c = '?';
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
}

int carradio_tuner(void) { return car_radio.linked && (car_radio.source == CR_FM || car_radio.source == CR_AM || car_radio.source == CR_DAB); }

int carradio_tick(unsigned now)
{
    static carradio_t next;
    unsigned char *m = audiosm_block();
    int st, src, ch, ready, k, changed, ask = 0;
    memset(&next, 0, sizeof next);
    audiosm_debug(&st, &src, &ch, &ready);
    if (m && ready) {
        asp_lock_bap();
        next.linked = 1;
        if (m[SRC_OK]) next.source = m[SRC];
        k = m[SRC_POS];
        if (next.source == CR_FM) sprintf(next.place, "%d,%d MHz", (875 + k) / 10, (875 + k) % 10);
        else if (next.source == CR_AM) sprintf(next.place, "%d kHz", (59 + k) * 9);
        if (m[LINES_OK]) for (k = 0; k < 3; k++) text16(next.line[k], sizeof next.line[k], m + LINES + 66 * k, 33);
        if (m[RTEXT_OK]) text16(next.text, sizeof next.text, m + RTEXT, 193);
        for (k = 0; k < 32; k++) {
            const unsigned char *e = m + SOURCES + 0x30 * k;
            if (u16(e) && e[2] == k) next.has[k] = next.has_list = 1;
        }
        if (next.source >= CR_FM && next.source <= CR_DAB) {
            for (k = 0; k < CR_STATIONS; k++) {
                const unsigned char *e = m + STATIONS + 0x48 * k;
                char name[72];
                if (!m[ST_OK + k]) continue;
                text16(name, sizeof name, e + 4, 33);
                if (!name[0]) continue;
                next.station[next.count].pos = (int)u16(e);
                strcpy(next.station[next.count++].name, name);
            }
            /* VwCommunicationExe asks for the list by itself after a change of source; only if nothing comes, we ask */
            if (next.source != list_src) { list_src = next.source; list_ms = now; list_tries = 0; }
            if (!next.count && list_tries < 3 && now - list_ms > 8000) {
                list_ms = now; list_tries++; ask = 1;
                memset(m + ST_OK, 0, 12);
                put16(m + WIN, 1); m[WIN + 2] = 0; m[WIN + 3] = 1; put16(m + WIN + 4, 6); m[WIN + 6] = 0;
                put16(m + L_STATE, 1);
            }
        } else list_src = 0;
        asp_unlock_bap();
    }
    if (ask) { plat_log("car radio: station list asked again"); audiosm_notify(119); }
    changed = memcmp(&next, &car_radio, sizeof next) != 0;
    if (changed && (next.source != car_radio.source || next.count != car_radio.count || next.linked != car_radio.linked))
        plat_log("car radio: linked %d, source %d %s, %d stored stations, sources told %d (FM %d AM %d DAB %d)", next.linked, next.source,
                 next.place, next.count, next.has_list, next.has[1], next.has[2], next.has[3]);
    car_radio = next;
    return changed;
}

int carradio_command(int command, int position, unsigned now)
{
    unsigned char *m = audiosm_block();
    int state, go = 1;
    if (!m || !carradio_tuner()) return 0;
    asp_lock_bap();
    state = (int)u16(m + R_STATE);
    /* the machine goes back to 0 with the radio's answer; one that never came may not block for ever */
    if (state != 0 && now - cmd_ms < 2500) go = 0;
    if (go) {
        put16(m + R_STATE, (unsigned)(command <= 7 ? command + 1 : 14));
        if (command <= 7) m[R_LAST] = (unsigned char)command;
        m[CMD] = (unsigned char)command;
        put16(m + CMD + 2, (unsigned)(command == CR_SELECT ? position : 0));
        m[CMD + 6] = 1;
        cmd_ms = now;
    }
    asp_unlock_bap();
    plat_log("car radio: command %d position %d, machine was %d%s", command, position, state, go ? "" : ", still busy");
    if (go) audiosm_notify(120);
    return go;
}
