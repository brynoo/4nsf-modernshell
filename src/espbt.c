/* espbt - see espbt.h and docs/architecture.md */
#include "espbt.h"

#include <string.h>

espbt_t espbt;

/* waiting times between connect attempts while the ESP32 does not answer, so it slows down quickly. While the module
 * looks for an ESP32 that is not there, music from the phone stops for about 10 s (device logs up to 2026-12-21: 9 of 16
 * attempts with music did that; 0.6 s when it is there). So with music on: two attempts at the start or after a lost
 * link, then only in a pause of the music, or after a quarter of an hour. */
static const unsigned delays[] = { 5000, 15000, 30000, 60000, 120000, 300000 };
#define MUSIC_TRIES 2
#define MUSIC_WAIT  900000
#define PAUSE_MS    4000             /* between two songs the stream stops for up to 2 s: that is no pause */

void espbt_init(unsigned now_ms)
{
    memset(&espbt, 0, sizeof espbt);
    espbt.next_try_ms = now_ms + delays[0];        /* give the phone the first seconds */
}

unsigned espbt_delay_ms(int tries)
{
    int n = (int)(sizeof delays / sizeof delays[0]);
    if (tries < 0) tries = 0;
    return delays[tries < n ? tries : n - 1];
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; }

int espbt_name_matches(const char *name)
{
    const char *p = ESPBT_NAME;
    if (!name) return 0;
    while (*p) {
        if (lower((unsigned char)*name) != lower((unsigned char)*p)) return 0;
        name++; p++;
    }
    return 1;                                      /* prefix: "MS-ESP32", "MS-ESP32-2" … */
}

int espbt_pick(int count, const char names[][48])
{
    int k;
    for (k = 0; k < count; k++)
        if (espbt_name_matches(names[k])) return k;
    return -1;
}

int espbt_should_try(unsigned now_ms, int call_active, int streaming)
{
    if (streaming) espbt.music_ms = now_ms ? now_ms : 1;
    if (espbt.connected) return 0;
    if ((int)(now_ms - espbt.next_try_ms) < 0) return 0;
    if (call_active) {                             /* never page during a call; look again soon */
        espbt.next_try_ms = now_ms + 10000;
        return 0;
    }
    if (espbt.music_ms && now_ms - espbt.music_ms < PAUSE_MS && espbt.tries >= MUSIC_TRIES
        && now_ms - espbt.last_try_ms < MUSIC_WAIT) { espbt.held = 1; return 0; }       /* asked again at the next tick */
    espbt.held = 0;
    espbt.last_try_ms = now_ms;
    espbt.next_try_ms = now_ms + espbt_delay_ms(espbt.tries);
    espbt.tries++;
    return 1;
}

void espbt_on_state(int up, const unsigned char *addr, unsigned now_ms)
{
    if (addr) { memcpy(espbt.addr, addr, 6); espbt.have_addr = 1; }
    if (up && !espbt.connected) espbt.connects++;
    if (!up && espbt.connected) {                  /* lost: try again soon, then slow down */
        espbt.tries = 0;
        espbt.next_try_ms = now_ms + delays[0];
    }
    if (up) espbt.tries = 0;
    espbt.connected = up != 0;
}

int espbt_is_esp_addr(const unsigned char *addr)
{
    return addr && espbt.have_addr && !memcmp(addr, espbt.addr, 6);
}

int espbt_chunk(int length, int offset)
{
    int left = length - offset;
    if (left <= 0) return 0;
    return left > ESPBT_CHUNK ? ESPBT_CHUNK : left;
}
