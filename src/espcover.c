/* espcover - see espcover.h */
#include "espcover.h"
#include "esplink.h"
#include "media.h"
#include "player.h"
#include "gfx.h"
#include "../esp32/ms_esp32_pan_live/main/coverpack.h"      /* the ESP32 packs the covers with the same file */

#include <string.h>

/* two are kept decoded: the song that plays and the one that comes next (its cover is here before it starts) */
static struct { unsigned key, used; int version, ok; uint32_t tint, px[PL_COVER * PL_COVER]; } dec[2];
static unsigned dec_clock;
static char asked[96];                                /* the title the screen wanted last, and what it got */
static unsigned got_key;
static int got_version;

/* A little sharper after decoding: costs no bytes on the slow link, and the finer coding of 0.7 has few blocks to bring
 * out. Unsharp mask, 3 x 3, amount 0.6, small steps left alone (noise) - chosen by eye against quality 78 and 95 */
static void sharpen(uint32_t *px, int side)
{
    static uint32_t row[3][PL_COVER];
    int x, y, c;
    if (side > PL_COVER) return;
    memcpy(row[1], px, side * sizeof *px);
    memcpy(row[2], px + side, side * sizeof *px);
    for (y = 1; y < side - 1; y++) {
        uint32_t *up, *mid, *down;
        memcpy(row[0], row[1], side * sizeof *px); memcpy(row[1], row[2], side * sizeof *px);
        memcpy(row[2], px + (y + 1) * side, side * sizeof *px);   /* the rows as they were, before this pass */
        up = row[0]; mid = row[1]; down = row[2];
        for (x = 1; x < side - 1; x++) {
            uint32_t out = 0;
            for (c = 0; c < 24; c += 8) {
                int m = mid[x] >> c & 255;
                int blur = (4 * m + 2 * ((up[x] >> c & 255) + (down[x] >> c & 255) + (mid[x - 1] >> c & 255) + (mid[x + 1] >> c & 255))
                            + (up[x - 1] >> c & 255) + (up[x + 1] >> c & 255) + (down[x - 1] >> c & 255) + (down[x + 1] >> c & 255) + 8) >> 4;
                int d = m - blur, v = m;
                if (d > 2 || d < -2) v = m + (d * 10 + (d > 0 ? 8 : -8)) / 16;
                out |= (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v) << c;
            }
            px[y * side + x] = out;
        }
    }
}

static int decode(const esp_pic_t *p)                 /* slot in dec[] */
{
    static unsigned char jpeg[4 * ESP_PIC_MAX];
    int k, n;
    for (k = 0; k < 2; k++) if (dec[k].key == p->key && dec[k].version == p->version) break;
    if (k == 2) {
        for (k = 0; k < 2 && dec[k].key != p->key; k++) { }
        if (k == 2) k = dec[1].used < dec[0].used;
        dec[k].key = p->key; dec[k].version = p->version;
        n = p->data[0] == 'C' ? cp_to_jpeg(p->data, p->size, jpeg, sizeof jpeg) : 0;
        dec[k].ok = !media_cover_scale(n ? jpeg : p->data, n ? n : p->size, PL_COVER, dec[k].px);
        if (dec[k].ok && p->data[0] == 'C' && p->data[1] * 4 >= 150) sharpen(dec[k].px, PL_COVER);      /* not the small quick one */
        if (dec[k].ok) dec[k].tint = gfx_average(dec[k].px, PL_COVER * PL_COVER);
    }
    dec[k].used = ++dec_clock;
    return k;
}

static esp_pic_t *newest(const char *title)           /* the cover of that song; "" = the last one named */
{
    const esp_name_t *best = NULL;
    int k;
    for (k = 0; k < ESP_NAMES; k++)
        if (esp_names[k].no && (!best || esp_names[k].no > best->no) && (!title[0] || espcover_title_matches(title, esp_names[k].title))) best = &esp_names[k];
    if (best) return esp_pic(best->key);
    return title[0] ? NULL : esp_pic_last();
}

int espcover_update(void)
{
    static int no;
    const esp_pic_t *p;
    if (esp.pic_no == no) return 0;
    no = esp.pic_no;
    p = newest(asked);
    if (p) decode(p);                                 /* first: this one stays when the next one needs a place */
    if (esp_pic_last()) decode(esp_pic_last());
    return (p ? p->key : 0) != got_key || (p ? p->version : 0) != got_version;      /* the screen shows something else */
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; }

/* "Song" matches "song", "Song - Remastered 2011" and "Song (feat. X)": the phone and Spotify's
 * web service may spell the same track slightly differently 🟡 */
int espcover_title_matches(const char *a, const char *b)
{
    int n = 0;
    if (!a || !b) return 0;
    while (*a && *b && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; n++; }
    if (!*a && !*b) return 1;
    if (!*a) a = b;                                   /* the longer rest */
    else if (*b) return 0;
    if (n >= 40) return 1;                            /* a long title, cut to fit the line */
    return !strncmp(a, " - ", 3) || !strncmp(a, " (", 2);
}

const uint32_t *espcover_for(const char *now_title, uint32_t *tint_out)
{
    const esp_pic_t *p;
    int k;
    strncpy(asked, now_title ? now_title : "", sizeof asked - 1);
    p = newest(asked);
    got_key = p ? p->key : 0; got_version = p ? p->version : 0;
    if (!p) return NULL;
    k = decode(p);
    if (!dec[k].ok) return NULL;
    if (tint_out) *tint_out = dec[k].tint;
    return dec[k].px;
}
