/* webradio - see webradio.h */
#include "webradio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void plat_log(const char *fmt, ...);

const wr_channel_t wr_channels[WR_CHANNELS] = {     /* the same order as in the ESP32's radio.c */
    { "Hits", "MEGARADIOmix" }, { "90er", "90s in the Mix" }, { "80er", "80s in the Mix" } };

webradio_t wr;
static unsigned char ring[WR_RING];
static volatile unsigned head, tail;                 /* written / read so far; the difference is what is stored */

static char first[96];                               /* the MSRADIO line */
static int first_len, greeted, metaint, until_meta, meta_len, meta_have;
static char meta[4096];

int wr_stored(void) { return (int)(head - tail); }
int wr_room(void) { return WR_RING - wr_stored(); }
void wr_flush(void) { head = tail = 0; }

void wr_link_begin(void)
{
    first_len = greeted = metaint = until_meta = meta_len = meta_have = 0;
    wr_flush();
}

int wr_take(void *ctx, unsigned char *out, int size)
{
    int n = wr_stored(), at = (int)(tail % WR_RING), k;
    (void)ctx;
    if (n > size) n = size;
    k = WR_RING - at < n ? WR_RING - at : n;
    memcpy(out, ring + at, k);
    memcpy(out + k, ring, n - k);
    tail += (unsigned)n;
    return n;
}

static void store(const char *p, int n)
{
    int at = (int)(head % WR_RING), k = WR_RING - at < n ? WR_RING - at : n;
    memcpy(ring + at, p, k);
    memcpy(ring, p + k, n - k);
    head += (unsigned)n;
    wr.bytes += (unsigned)n;
}

static int utf8_ok(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int more = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1;
        if (more < 0) return 0;
        for (p++; more; more--, p++) if ((*p & 0xC0) != 0x80) return 0;
    }
    return 1;
}

static void copy_text(char *out, int size, const char *s, int n, int latin1)
{
    int o = 0;
    while (n > 0 && *s == ' ') { s++; n--; }
    while (n > 0 && s[n - 1] == ' ') n--;
    for (; n > 0 && o + 3 < size; s++, n--) {
        unsigned char c = (unsigned char)*s;
        if (c < 32) continue;
        if (latin1 && c >= 0x80) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else out[o++] = (char)c;
    }
    while (!latin1 && n > 0 && o > 0 && ((unsigned char)out[o - 1] & 0xC0) == 0x80) o--;      /* cut inside a character */
    if (!latin1 && n > 0 && o > 0 && (unsigned char)out[o - 1] >= 0xC0) o--;
    out[o] = 0;
}

static void take_title(void)                         /* StreamTitle='Artist - Title';StreamUrl='...'; */
{
    char *t = strstr(meta, "StreamTitle='"), *e, *dash;
    char artist[96], title[96];
    int latin1;
    if (!t) return;
    t += 13;
    if (!(e = strstr(t, "';"))) e = t + strlen(t);
    *e = 0;
    latin1 = !utf8_ok(t);
    dash = strstr(t, " - ");
    if (dash) { copy_text(artist, sizeof artist, t, (int)(dash - t), latin1); copy_text(title, sizeof title, dash + 3, (int)strlen(dash + 3), latin1); }
    else { artist[0] = 0; copy_text(title, sizeof title, t, (int)strlen(t), latin1); }
    if (strcmp(artist, wr.artist) || strcmp(title, wr.title)) { strcpy(wr.artist, artist); strcpy(wr.title, title); wr.title_no++; }
}

int wr_feed(const char *p, int n)
{
    while (n > 0 && !greeted) {
        char c = *p++;
        n--;
        if (c != '\n') { if (first_len < (int)sizeof first - 1) first[first_len++] = c; continue; }
        first[first_len] = 0;
        if (strncmp(first, "MSRADIO OK ", 11)) {
            const char *why = !strncmp(first, "MSRADIO ERR ", 12) ? first + 12 : "Das Datenmodul braucht die neue Version";
            copy_text(wr.error, sizeof wr.error, why, (int)strlen(why), 0);
            return 0;
        }
        metaint = atoi(first + 11);
        if (metaint < 0 || metaint > 1000000) metaint = 0;
        until_meta = metaint;
        greeted = 1;
    }
    while (n > 0) {
        int k = n;
        if (!metaint) { store(p, n); return 1; }
        if (until_meta > 0) {
            if (k > until_meta) k = until_meta;
            store(p, k);
            until_meta -= k;
        } else if (until_meta == 0) {                /* the length byte */
            meta_len = (unsigned char)*p * 16; meta_have = 0; k = 1;
            until_meta = meta_len ? -1 : metaint;
        } else {
            if (k > meta_len - meta_have) k = meta_len - meta_have;
            memcpy(meta + meta_have, p, k);          /* 255 * 16 < sizeof meta */
            meta_have += k;
            if (meta_have == meta_len) { meta[meta_len] = 0; take_title(); until_meta = metaint; }
        }
        p += k; n -= k;
    }
    return 1;
}

/* ---------------------------------------------------------------- driver */

void webradio_play(int channel)
{
    if (channel < 0 || channel >= WR_CHANNELS) return;
    if (wr.wanted && wr.channel == channel && wr.state != WR_FAILED) return;
    plat_log("webradio: channel %d", channel);
    wr.rate = -1; wr.dry = 0;
    if (wr.channel != channel) { wr.artist[0] = wr.title[0] = 0; wr.title_no++; }
    wr.error[0] = 0;
    wr.channel = channel;
    wr.state = WR_CONNECTING;
    wr.wanted = 1;
    wrp_wake();
}

void webradio_stop(void)
{
    if (!wr.wanted && wr.state == WR_OFF) return;
    plat_log("webradio: off, %u KB since the start", wr.bytes / 1024);
    wr.wanted = 0; wr.held = 0;
    wr.state = WR_OFF;
    wrp_wake();
}

void webradio_hold(int on)
{
    if (on == wr.held || (on && !wr.wanted)) return;
    wr.held = on;
    if (!on && wr.wanted) wr.state = WR_CONNECTING;
    wrp_wake();
}

int webradio_percent(void)
{
    int n = wr_stored();
    return n >= WR_START ? 100 : n * 100 / WR_START;
}

int webradio_redraw(void)
{
    static int state, percent, held;
    static unsigned title;
    if (!wr.wanted && wr.state != WR_FAILED) wr.state = WR_OFF;
    int p = wr.state == WR_BUFFERING ? webradio_percent() / 5 : 0, changed;
    changed = state != wr.state || percent != p || title != wr.title_no || held != wr.held;
    state = wr.state; percent = p; title = wr.title_no; held = wr.held;
    return changed;
}
