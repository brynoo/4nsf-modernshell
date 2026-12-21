/* cover_decode for the ESP32: TJpgDec in the ROM (baseline JPEG only) */
#include "cover.h"

#include <stdlib.h>
#include <string.h>

#include "rom/tjpgd.h"

#define POOL   3100

typedef struct { cover_read_t read; int w, h; cover_piece_t piece; void *arg; } src_t;

static UINT feed(JDEC *d, BYTE *buf, UINT n)
{
    src_t *s = d->device;
    BYTE skip[64];
    UINT done = 0;
    int k;
    if (buf) { k = s->read(buf, (int)n); return k > 0 ? k : 0; }
    while (done < n && (k = s->read(skip, n - done < sizeof skip ? (int)(n - done) : (int)sizeof skip)) > 0) done += k;
    return done;
}

static UINT take(JDEC *d, void *px, JRECT *r)
{
    src_t *s = d->device;
    int n = r->right - r->left + 1, y;
    for (y = r->top; y <= r->bottom; y++, px = (BYTE *)px + 3 * n)
        if (!s->piece(s->arg, r->left, y, n, s->w, s->h, px)) return 0;
    return 1;
}

int cover_decode(cover_read_t read, cover_piece_t piece, void *arg)
{
    src_t s = { .read = read, .piece = piece, .arg = arg };
    JDEC d;
    void *pool = malloc(POOL);
    int ok = 0;
    if (pool && jd_prepare(&d, feed, pool, POOL, &s) == JDR_OK) {
        int half = d.width >= 500;                                 /* 640: every second pixel is enough */
        s.w = d.width >> half; s.h = d.height >> half;
        ok = jd_decomp(&d, take, half) == JDR_OK;
    }
    free(pool);
    return ok;
}
