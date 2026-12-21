/* gfx - see gfx.h */
#include "gfx.h"

#include <math.h>
/* use the double versions: coredll on CE 6 surely exports floor/ceil/sqrt,
 * the float variants are not verified on the unit */
#undef floorf
#undef ceilf
#undef sqrtf
#define floorf(v) ((float)floor((double)(v)))
#define ceilf(v)  ((float)ceil((double)(v)))
#define sqrtf(v)  ((float)sqrt((double)(v)))
#undef cosf
#undef sinf
#define cosf(v)   ((float)cos((double)(v)))
#define sinf(v)   ((float)sin((double)(v)))
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../third_party/stb_truetype.h"

color_t gfx_fb[GFX_W * GFX_H];
float gfx_tracking = 0;                 /* extra px between letters, reset by the caller */

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* clip rectangle: every pixel write goes through blend() or gfx_fill_rect() and is cut to it */
static int clip_x0 = 0, clip_y0 = 0, clip_x1 = GFX_W, clip_y1 = GFX_H;

void gfx_clip(int x, int y, int w, int h)
{
    clip_x0 = x < 0 ? 0 : x;
    clip_y0 = y < 0 ? 0 : y;
    clip_x1 = x + w > GFX_W ? GFX_W : x + w;
    clip_y1 = y + h > GFX_H ? GFX_H : y + h;
}

void gfx_noclip(void)
{
    clip_x0 = 0; clip_y0 = 0; clip_x1 = GFX_W; clip_y1 = GFX_H;
}

/* opacity of the following shapes (fills, rounded boxes, circles), 256 = solid; set with
 * gfx_opacity() around translucent panels and back to 1 afterwards */
static int opacity = 256;

/* cost counters (performance log): pixels blended / filled, glyphs rasterised and the time it took */
static unsigned st_blend, st_fill, st_glyphs, st_glyph_ms;
static unsigned (*st_clock)(void);
enum { ST_TEXT, ST_RRECT, ST_CIRCLE, ST_ICON, ST_COUNT };
static unsigned st_ms[ST_COUNT], st_n[ST_COUNT], ic_t0;
const char *gfx_cost_text(void)             /* time per kind since the last call (ms, calls) */
{
    static char b[160];
    sprintf(b, "text %u ms/%u, round rects %u ms/%u, circles %u ms/%u, icons %u ms/%u",
            st_ms[ST_TEXT], st_n[ST_TEXT], st_ms[ST_RRECT], st_n[ST_RRECT], st_ms[ST_CIRCLE], st_n[ST_CIRCLE],
            st_ms[ST_ICON], st_n[ST_ICON]);
    memset(st_ms, 0, sizeof st_ms); memset(st_n, 0, sizeof st_n);
    return b;
}
void gfx_set_clock(unsigned (*fn)(void)) { st_clock = fn; }
void gfx_stats(unsigned *blend_px, unsigned *fill_px, unsigned *glyphs, unsigned *glyph_ms)
{
    *blend_px = st_blend; *fill_px = st_fill; *glyphs = st_glyphs; *glyph_ms = st_glyph_ms;
    st_blend = st_fill = st_glyphs = st_glyph_ms = 0;
}

void gfx_opacity(float a) { opacity = (int)(clampf(a, 0, 1) * 256); }

/* the same with an integer coverage 0..255 (no float: the unit's CPU has no FPU) */
static void blend8(int x, int y, color_t c, int a)
{
    color_t *p, d;
    int r, g, b;
    if (x < clip_x0 || y < clip_y0 || x >= clip_x1 || y >= clip_y1 || a <= 0)
        return;
    if (opacity < 256) a = a * opacity >> 8;
    st_blend++;
    p = &gfx_fb[y * GFX_W + x];
    if (a >= 255) { *p = c; return; }
    a += a >> 7;                                      /* 0..255 -> 0..256 */
    d = *p;
    r = (int)((d >> 16) & 255) + ((((int)((c >> 16) & 255) - (int)((d >> 16) & 255)) * a) >> 8);
    g = (int)((d >> 8) & 255)  + ((((int)((c >> 8) & 255)  - (int)((d >> 8) & 255))  * a) >> 8);
    b = (int)(d & 255)         + ((((int)(c & 255)         - (int)(d & 255))         * a) >> 8);
    *p = ((color_t)r << 16) | ((color_t)g << 8) | (color_t)b;
}

static void blend(int x, int y, color_t c, float a)
{
    color_t *p, d;
    int r, g, b, ia;
    if (opacity < 256) a = a * opacity / 256.0f;
    st_blend++;

    if (x < clip_x0 || y < clip_y0 || x >= clip_x1 || y >= clip_y1 || a <= 0.0f)
        return;
    p = &gfx_fb[y * GFX_W + x];
    if (a >= 1.0f) { *p = c; return; }
    d = *p;
    ia = (int)(a * 256.0f);
    r = (int)((d >> 16) & 255) + ((((int)((c >> 16) & 255) - (int)((d >> 16) & 255)) * ia) >> 8);
    g = (int)((d >> 8) & 255)  + ((((int)((c >> 8) & 255)  - (int)((d >> 8) & 255))  * ia) >> 8);
    b = (int)(d & 255)         + ((((int)(c & 255)         - (int)(d & 255))         * ia) >> 8);
    *p = ((color_t)r << 16) | ((color_t)g << 8) | (color_t)b;
}

/* ---- light theme: every colour handed to a drawing call is turned around here. Greys (background, cards,
 * text) swap light for dark with their tint kept; real colours stay, the light ones a little darker so they
 * read on white. 0x000000 and 0xFFFFFF stay (scrims; white signs on coloured buttons). Pictures (gfx_image) are never touched; gfx_keep(1)..(0)
 * draws a part as it is (road signs, the map). */
static int theme_light, keep_n;
static color_t th_in = 1, th_out = 1;           /* last one: most calls repeat the colour before */
void gfx_theme(int light) { theme_light = light; th_in = th_out = 1; }
int  gfx_theme_light(void) { return theme_light; }
void gfx_keep(int on) { keep_n += on ? 1 : -1; if (keep_n < 0) keep_n = 0; }
color_t gfx_th(color_t c)
{
    int r, g, b, mx, mn, l2, d, sat;
    if (!theme_light || keep_n || !(c & 0xFFFFFF) || (c & 0xFFFFFF) == 0xFFFFFF) return c;   /* pure black and white: as given */
    if (c == th_in) return th_out;
    th_in = c;
    r = (int)(c >> 16 & 255); g = (int)(c >> 8 & 255); b = (int)(c & 255);
    mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    l2 = mx + mn;                                   /* 2 x lightness, 0..510 */
    d = mx - mn;
    sat = l2 == 0 || l2 == 510 ? 0 : d * 256 / (l2 <= 255 ? l2 : 510 - l2);
    if (sat < 72) {                                 /* grey-ish: lightness turned around, tint kept */
        int nl2 = 30 + (510 - l2) * 470 / 510;      /* 2 x new lightness: dark 0.06 .. light 0.98 */
        int sh = (nl2 - l2) / 2;
        r += sh; g += sh; b += sh;
    } else if (l2 >= 60 && l2 < 200) {              /* dark colour (a tinted card): a light tint of it */
        r = 255 - (255 - r * 255 / mx) / 4; g = 255 - (255 - g * 255 / mx) / 4; b = 255 - (255 - b * 255 / mx) / 4;
    } else if (l2 > 280) {                          /* light colour: a little darker for white ground */
        r = r * 205 / 256; g = g * 205 / 256; b = b * 205 / 256;
    }
    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
    th_out = (color_t)(r << 16 | g << 8 | b);
    return th_out;
}

void gfx_clear(color_t c)
{
    int i;
    c = gfx_th(c);
    for (i = 0; i < GFX_W * GFX_H; i++)
        gfx_fb[i] = c;
}

static color_t mix(color_t a, color_t b, int t);

void gfx_fill_rect(int x, int y, int w, int h, color_t c)
{
    int i, j;
    c = gfx_th(c);
    if (w > 0 && h > 0) st_fill += (unsigned)(w * h);
    if (opacity < 256) {                  /* red + blue and green blended two at a time */
        unsigned t = (unsigned)opacity, u = 256 - t, crb = (c & 0xFF00FF) * t, cg = (c & 0x00FF00) * t;
        for (j = y < clip_y0 ? clip_y0 : y; j < y + h && j < clip_y1; j++) {
            color_t *p = &gfx_fb[j * GFX_W + (x < clip_x0 ? clip_x0 : x)], *e = &gfx_fb[j * GFX_W + (x + w < clip_x1 ? x + w : clip_x1)];
            for (; p < e; p++)
                *p = (((*p & 0xFF00FF) * u + crb) >> 8 & 0xFF00FF) | (((*p & 0x00FF00) * u + cg) >> 8 & 0x00FF00);
        }
        return;
    }
    {
        int x0 = x < clip_x0 ? clip_x0 : x, x1 = x + w < clip_x1 ? x + w : clip_x1;
        if (x0 >= x1) return;
        for (j = y < clip_y0 ? clip_y0 : y; j < y + h && j < clip_y1; j++) {
            color_t *p = &gfx_fb[j * GFX_W + x0];
            for (i = x1 - x0; i >= 8; i -= 8, p += 8) { p[0] = c; p[1] = c; p[2] = c; p[3] = c; p[4] = c; p[5] = c; p[6] = c; p[7] = c; }
            while (i-- > 0) *p++ = c;
        }
    }
}

static color_t mix(color_t a, color_t b, int t)        /* t 0..256 */
{
    int r = (int)((a >> 16) & 255) + ((((int)((b >> 16) & 255) - (int)((a >> 16) & 255)) * t) >> 8);
    int g = (int)((a >> 8) & 255)  + ((((int)((b >> 8) & 255)  - (int)((a >> 8) & 255))  * t) >> 8);
    int bl = (int)(a & 255)        + ((((int)(b & 255)         - (int)(a & 255))         * t) >> 8);
    return ((color_t)r << 16) | ((color_t)g << 8) | (color_t)bl;
}

color_t gfx_mix(color_t a, color_t b, float t)
{
    return mix(a, b, (int)(clampf(t, 0, 1) * 256));
}

void gfx_vgradient(int x, int y, int w, int h, color_t top, color_t bottom)
{
    int j;
    top = gfx_th(top); bottom = gfx_th(bottom);
    keep_n++;
    for (j = 0; j < h; j++)
        gfx_fill_rect(x, y + j, w, 1, mix(top, bottom, h > 1 ? j * 256 / (h - 1) : 0));
    keep_n--;
}

/* coverage of a rounded box at pixel centre (px, py): 0..1 */
static float rbox_cover(float px, float py, float x, float y, float w, float h, float r)
{
    float qx = fabsf(px - (x + w / 2)) - (w / 2 - r);
    float qy = fabsf(py - (y + h / 2)) - (h / 2 - r);
    float ox, oy, d;
    if (qx <= -1 || qy <= -1) {                       /* well inside the straight parts */
        if (qx <= -1 && qy <= -1) return 1;
    }
    ox = qx > 0 ? qx : 0; oy = qy > 0 ? qy : 0;
    d = (ox > 0 && oy > 0 ? sqrtf(ox * ox + oy * oy) : ox + oy)
      + (qx > qy ? (qx < 0 ? qx : 0) : (qy < 0 ? qy : 0)) - r;
    return clampf(0.5f - d, 0, 1);
}

void gfx_image(int x, int y, int w, int h, const color_t *px, float r)
{
    int i, j, from = x < clip_x0 ? clip_x0 - x : 0, to = x + w > clip_x1 ? clip_x1 - x : w;
    int c = r > 0 ? (int)(r + 1) + 1 : 0;               /* size of the corners that are blended */
    if (2 * c > w) c = (w + 1) / 2;
    if (from >= to) return;
    for (j = y < clip_y0 ? clip_y0 - y : 0; j < h && y + j < clip_y1; j++) {
        const color_t *s = px + j * w;
        color_t *d = gfx_fb + (y + j) * GFX_W + x;
        int a = from, b = to;
        if (c && (j < r + 1 || j >= h - r - 1)) {        /* a line with corners: left and right pixel by pixel */
            if (a < c) a = c;
            if (b > w - c) b = w - c;
            for (i = from; i < to && i < c; i++) blend(x + i, y + j, s[i], rbox_cover(i + 0.5f, j + 0.5f, 0, 0, (float)w, (float)h, r));
            for (i = from > w - c ? from : w - c; i < to; i++) if (i >= c) blend(x + i, y + j, s[i], rbox_cover(i + 0.5f, j + 0.5f, 0, 0, (float)w, (float)h, r));
        }
        if (a < b) memcpy(d + a, s + a, (b - a) * sizeof *d);
    }
}

color_t gfx_average(const color_t *px, int n)
{
    unsigned long r = 0, g = 0, b = 0;
    int k;
    if (n <= 0) return 0;
    for (k = 0; k < n; k++) {
        r += (px[k] >> 16) & 255; g += (px[k] >> 8) & 255; b += px[k] & 255;
    }
    return (color_t)(((r / n) << 16) | ((g / n) << 8) | (b / n));
}

static void round_rect_raw(float x, float y, float w, float h, float r, color_t c);
void gfx_round_rect(float x, float y, float w, float h, float r, color_t c)
{
    unsigned t0 = st_clock ? st_clock() : 0;
    c = gfx_th(c);
    keep_n++;                            /* the inside is filled with gfx_fill_rect: turned once only */
    round_rect_raw(x, y, w, h, r, c);
    keep_n--;
    if (st_clock) st_ms[ST_RRECT] += st_clock() - t0;
    st_n[ST_RRECT]++;
}
/* Edges of round shapes, kept: the unit computes floats in software, a rounded box took 1.1 ms and a circle 0.8 ms
 * (log 2026-12-19) though nearly all of them are the same few shapes again and again. 0..255, 255 = solid. */
#define SH_N   96
#define SH_MAX 52
typedef struct { float r, fx, fy; int n; uint8_t *a; } shape_t;      /* n x n pixels; fx < 0: corner of a box */
static shape_t *shape(float r, float fx, float fy, int n, int *fresh)
{
    static shape_t sh[SH_N];
    unsigned h = (unsigned)(int)(r * 64) * 31u + (unsigned)(int)(fx * 64) * 7u + (unsigned)(int)(fy * 64) * 131u;
    shape_t *s = &sh[h % SH_N];
    *fresh = 0;
    if (s->a && s->r == r && s->fx == fx && s->fy == fy) return s;
    if (!s->a && !(s->a = (uint8_t *)malloc(SH_MAX * SH_MAX))) return NULL;
    s->r = r; s->fx = fx; s->fy = fy; s->n = n; *fresh = 1;
    return s;
}
static uint8_t cover8(float a) { a = clampf(a, 0, 1); return a >= 1 ? 255 : (uint8_t)(a * 255); }

static int round_rect_fast(float x, float y, float w, float h, float r, color_t c)
{
    int X = (int)x, Y = (int)y, W = (int)w, H = (int)h, n, i, j, fresh;
    shape_t *s;
    if (X != x || Y != y || W != w || H != h || r < 1) return 0;
    n = (int)ceilf(r) + 1;
    if (n > SH_MAX || W < 2 * n || h < 2 * r) return 0;
    if (!(s = shape(r, -1, 0, n, &fresh))) return 0;
    if (fresh)
        for (j = 0; j < n; j++) for (i = 0; i < n; i++) {
            float ox = r - (i + 0.5f), oy = r - (j + 0.5f), d;
            if (ox > 0 && oy > 0) d = sqrtf(ox * ox + oy * oy) - r;
            else d = (ox > oy ? ox : oy) - r;
            s->a[j * n + i] = cover8(0.5f - d);
        }
    for (j = 0; j < H; j++) {
        int jj = j < H - 1 - j ? j : H - 1 - j, k;
        const uint8_t *a;
        if (jj >= n) {                       /* the straight part in one go */
            gfx_fill_rect(X, Y + j, W, H - 2 * j, c);
            j = H - 1 - j;
            continue;
        }
        a = s->a + jj * n;
        for (k = 0; k < n && a[k] < 255; k++) { blend8(X + k, Y + j, c, a[k]); blend8(X + W - 1 - k, Y + j, c, a[k]); }
        gfx_fill_rect(X + k, Y + j, W - 2 * k, 1, c);
    }
    return 1;
}

static int circle_fast(float cx, float cy, float r, color_t c)
{
    float bx = floorf(cx), by = floorf(cy);
    int m = (int)ceilf(r) + 1, n = 2 * m + 1, i, j, fresh, X = (int)bx - m, Y = (int)by - m;
    shape_t *s;
    if (n > SH_MAX || r <= 0 || !(s = shape(r, cx - bx, cy - by, n, &fresh))) return 0;
    if (fresh)
        for (j = 0; j < n; j++) for (i = 0; i < n; i++) {
            float dx = i - m + 0.5f - s->fx, dy = j - m + 0.5f - s->fy;
            s->a[j * n + i] = cover8(r - sqrtf(dx * dx + dy * dy) + 0.5f);
        }
    for (j = 0; j < n; j++) {
        const uint8_t *a = s->a + j * n;
        for (i = 0; i < n; i++) if (a[i]) blend8(X + i, Y + j, c, a[i]);
    }
    return 1;
}

static void round_rect_raw(float x, float y, float w, float h, float r, color_t c)
{
    int x0 = (int)floorf(x), y0 = (int)floorf(y), x1 = (int)ceilf(x + w), y1 = (int)ceilf(y + h);
    int i, j;

    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r < 0) r = 0;
    if (round_rect_fast(x, y, w, h, r, c)) return;
    /* row by row (two square roots per row instead of one per pixel: the unit's CPU computes
     * floats in software; pills used to fall back to "every pixel exact", ~100 ms each):
     *   solid  = pixel centre at least 0.5 inside  -> one fill per row
     *   empty  = pixel centre at least 0.5 outside -> skipped
     *   only the pixels in between get the exact coverage (identical to the reference) */
    for (j = y0; j < y1; j++) {
        float py = j + 0.5f, cyt = y + r, cyb = y + h - r;
        float dy = py < cyt ? cyt - py : py > cyb ? py - cyb : 0;
        float in = r - 0.5f, out = r + 0.5f, s_lo = 1, s_hi = 0, o_lo, o_hi;
        int s0 = x1, s1 = x0 - 1, e0 = x0, e1 = x1 - 1;
        if (dy > out) continue;                               /* the whole row is outside */
        {   /* outer limits: beyond them coverage is 0 */
            float half = sqrtf(out * out - dy * dy);
            o_lo = x + r - half; o_hi = x + w - r + half;
            e0 = (int)floorf(o_lo - 0.5f) - 1; e1 = (int)ceilf(o_hi - 0.5f) + 1;
            if (e0 < x0) e0 = x0;
            if (e1 > x1 - 1) e1 = x1 - 1;
        }
        if (in >= 0 && dy <= in) {                           /* inner limits: solid */
            float half = dy > 0 ? sqrtf(in * in - dy * dy) : in;
            s_lo = x + r - half + 1e-3f; s_hi = x + w - r + half - 1e-3f;
        } else if (in < 0 && py >= y + 0.5f + 1e-3f && py <= y + h - 0.5f - 1e-3f) {
            s_lo = x + 0.5f + 1e-3f; s_hi = x + w - 0.5f - 1e-3f;   /* sharp corners */
        }
        if (s_hi >= s_lo) {
            s0 = (int)ceilf(s_lo - 0.5f); s1 = (int)floorf(s_hi - 0.5f);
            if (s1 >= s0) gfx_fill_rect(s0, j, s1 - s0 + 1, 1, c);
            else { s0 = x1; s1 = x0 - 1; }
        }
        for (i = e0; i <= e1; i++) {
            if (i >= s0 && i <= s1) { i = s1; continue; }
            {
                float px = i + 0.5f;
                float qx = fabsf(px - (x + w / 2)) - (w / 2 - r);
                float qy = fabsf(py - (y + h / 2)) - (h / 2 - r);
                float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
                float d = (ox > 0 && oy > 0 ? sqrtf(ox * ox + oy * oy) : ox + oy)
                        + (qx > qy ? (qx < 0 ? qx : 0) : (qy < 0 ? qy : 0)) - r;
                blend(i, j, c, clampf(0.5f - d, 0, 1));
            }
        }
    }
}

#ifdef GFX_REFERENCE
/* slow exact version, only for the test that checks the fast one */
void gfx_round_rect_ref(float x, float y, float w, float h, float r, color_t c)
{
    int x0 = (int)floorf(x), y0 = (int)floorf(y), x1 = (int)ceilf(x + w), y1 = (int)ceilf(y + h);
    int i, j;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (j = y0; j < y1; j++) {
        float py = j + 0.5f;
        for (i = x0; i < x1; i++) {
            float px = i + 0.5f;
            /* signed distance to a rounded box */
            float qx = fabsf(px - (x + w / 2)) - (w / 2 - r);
            float qy = fabsf(py - (y + h / 2)) - (h / 2 - r);
            float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
            float d = sqrtf(ox * ox + oy * oy) + (qx > qy ? (qx < 0 ? qx : 0) : (qy < 0 ? qy : 0)) - r;
            blend(i, j, c, clampf(0.5f - d, 0, 1));
        }
    }
}
#endif

/* row by row: the inside of each row is one solid span (one square root per row), only the
 * pixels near the rim get an exact coverage */
static void circle_raw(float cx, float cy, float r, color_t c);
void gfx_circle(float cx, float cy, float r, color_t c)
{
    unsigned t0 = st_clock ? st_clock() : 0;
    c = gfx_th(c);
    keep_n++;
    circle_raw(cx, cy, r, c);
    keep_n--;
    if (st_clock) st_ms[ST_CIRCLE] += st_clock() - t0;
    st_n[ST_CIRCLE]++;
}
static void circle_raw(float cx, float cy, float r, color_t c)
{
    int i, j;
    if (circle_fast(cx, cy, r, c)) return;
    for (j = (int)floorf(cy - r); j <= (int)ceilf(cy + r); j++) {
        float dy = j + 0.5f - cy, in2 = (r - 1) * (r - 1) - dy * dy;
        int s0 = 1, s1 = 0;
        if (r > 2 && in2 > 0) {                       /* solid span: distance < r - 1 */
            float hw = sqrtf(in2);
            s0 = (int)ceilf(cx - hw - 0.5f); s1 = (int)floorf(cx + hw - 0.5f);
            if (s1 >= s0) gfx_fill_rect(s0, j, s1 - s0 + 1, 1, c);
        }
        for (i = (int)floorf(cx - r); i <= (int)ceilf(cx + r); i++) {
            float dx;
            if (i >= s0 && i <= s1) { i = s1; continue; }
            dx = i + 0.5f - cx;
            blend(i, j, c, clampf(r - sqrtf(dx * dx + dy * dy) + 0.5f, 0, 1));
        }
    }
}

/* ---------------------------------------------------------------- text */

static stbtt_fontinfo fonts[FONT_COUNT];
static int font_ok[FONT_COUNT];

int gfx_set_font(int font, const unsigned char *data)
{
    if (font < 0 || font >= FONT_COUNT || !data)
        return -1;
    if (!stbtt_InitFont(&fonts[font], data, stbtt_GetFontOffsetForIndex(data, 0)))
        return -1;
    font_ok[font] = 1;
    return 0;
}

#define SUBPIXELS 4
#define CACHE_SIZE 2048

typedef struct {
    int used, font, cp, size10, phase;
    int w, h, xoff, yoff;
    unsigned char *bitmap;
} glyph_t;

static glyph_t cache[CACHE_SIZE];

static glyph_t *glyph(int font, float size, int cp, int phase)
{
    int size10 = (int)(size * 10 + 0.5f);
    unsigned h = ((unsigned)cp * 2654435761u) ^ ((unsigned)size10 * 40503u) ^ ((unsigned)font << 7) ^ (unsigned)phase;
    glyph_t *g = &cache[h % CACHE_SIZE];
    float scale;

    if (g->used && g->font == font && g->cp == cp && g->size10 == size10 && g->phase == phase)
        return g;
    if (g->used)
        free(g->bitmap);
    scale = stbtt_ScaleForMappingEmToPixels(&fonts[font], size);
    st_glyphs++;
    {
    unsigned t0 = st_clock ? st_clock() : 0;
    g->used = 1; g->font = font; g->cp = cp; g->size10 = size10; g->phase = phase;
    g->bitmap = stbtt_GetCodepointBitmapSubpixel(&fonts[font], scale, scale,
                                                 (float)phase / SUBPIXELS, 0.0f, cp,
                                                 &g->w, &g->h, &g->xoff, &g->yoff);
    if (st_clock) st_glyph_ms += st_clock() - t0;
    }
    return g;
}

static int utf8_next(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    int cp;
    if (!*p) return 0;
    if (p[0] < 0x80) { cp = p[0]; *s += 1; }
    else if ((p[0] & 0xE0) == 0xC0 && p[1]) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); *s += 2; }
    else if ((p[0] & 0xF0) == 0xE0 && p[1] && p[2]) { cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); *s += 3; }
    else if (p[1] && p[2] && p[3]) { cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); *s += 4; }
    else { cp = '?'; *s += 1; }
    return cp;
}

float gfx_line_height(float size) { return size * 1.21f; }

/* draws (if draw != 0) and measures; stops before the glyph that would pass max_w */
static float text_run_raw(int font, float size, float x, float y, color_t c, const char *s,
                          int draw, float max_w, const char **stopped_at);
static float text_run(int font, float size, float x, float y, color_t c, const char *s,
                      int draw, float max_w, const char **stopped_at)
{
    unsigned t0 = st_clock ? st_clock() : 0;
    float w = text_run_raw(font, size, x, y, c, s, draw, max_w, stopped_at);
    if (st_clock) st_ms[ST_TEXT] += st_clock() - t0;
    st_n[ST_TEXT]++;
    return w;
}
static float text_run_raw(int font, float size, float x, float y, color_t c, const char *s,
                          int draw, float max_w, const char **stopped_at)
{
    stbtt_fontinfo *f = &fonts[font];
    float scale, pen = x, baseline;
    int ascent, descent, gap, prev = 0, cp;
    const char *here;

    if (!font_ok[font])
        return 0;
    scale = stbtt_ScaleForMappingEmToPixels(f, size);
    stbtt_GetFontVMetrics(f, &ascent, &descent, &gap);
    /* CSS: the font's content box is centred in the line box */
    baseline = y + (gfx_line_height(size) - (ascent - descent) * scale) / 2 + ascent * scale;

    for (;;) {
        int adv, lsb;
        here = s;
        cp = utf8_next(&s);
        if (!cp)
            break;
        if (prev)
            pen += stbtt_GetCodepointKernAdvance(f, prev, cp) * scale;
        stbtt_GetCodepointHMetrics(f, cp, &adv, &lsb);
        if (max_w > 0 && pen + adv * scale - x > max_w) {
            if (stopped_at) *stopped_at = here;
            return pen - x;
        }
        if (draw) {
            float fx = floorf(pen);
            int phase = (int)((pen - fx) * SUBPIXELS);
            glyph_t *g = glyph(font, size, cp, phase);
            int gx = (int)fx + g->xoff, gy = (int)floorf(baseline + 0.5f) + g->yoff, i, j;
            for (j = 0; j < g->h; j++)
                for (i = 0; i < g->w; i++) {
                    unsigned char a = g->bitmap[j * g->w + i];
                    if (a)
                        blend8(gx + i, gy + j, c, a);
                }
        }
        pen += adv * scale + gfx_tracking;
        prev = cp;
    }
    if (stopped_at) *stopped_at = NULL;
    return pen - x;
}

float gfx_text_width(int font, float size, const char *s)
{
    return text_run(font, size, 0, 0, 0, s, 0, 0, NULL);
}

float gfx_text(int font, float size, float x, float y, color_t c, const char *s)
{
    return text_run(font, size, x, y, gfx_th(c), s, 1, 0, NULL);
}

float gfx_text_fit(int font, float size, float x, float y, float max_w, color_t c, const char *s)
{
    const char *stop;
    float ell, w;
    char buf[256];
    size_t n;

    if (gfx_text_width(font, size, s) <= max_w)
        return gfx_text(font, size, x, y, c, s);
    ell = gfx_text_width(font, size, "\xE2\x80\xA6");
    text_run(font, size, x, y, c, s, 0, max_w - ell, &stop);
    n = stop ? (size_t)(stop - s) : strlen(s);
    while (n > 0 && s[n - 1] == ' ')
        n--;
    if (n > sizeof buf - 4) n = sizeof buf - 4;
    memcpy(buf, s, n);
    memcpy(buf + n, "\xE2\x80\xA6", 4);
    w = gfx_text(font, size, x, y, c, buf);
    return w;
}

/* ---------------------------------------------------------------- icons */

#define ICON_MAX 64
static unsigned char cov[ICON_MAX * ICON_MAX];
static float ic_x, ic_y, ic_scale, ic_stroke;
static int ic_px;

/* coverage cache: the coverage of an icon does not depend on its position (local pixel grid),
 * so a keyed icon is computed once and later only blended (computing it costs square roots per
 * pixel in software floating point: the dock alone took ~190 ms per frame in the emulator) */
#define IC_CACHE 128
typedef struct { unsigned key; int layer, px, stroke100; unsigned char *cov; } icache_t;
static icache_t icache[IC_CACHE];
static unsigned ic_key;
static int ic_layer, ic_skip;
static icache_t *ic_slot;

void icon_key(unsigned key) { ic_key = key; ic_layer = 0; ic_skip = 0; }

void icon_begin(float x, float y, float size, float stroke_width)
{
    ic_x = x; ic_y = y;
    ic_px = (int)ceilf(size) + 2;
    if (ic_px > ICON_MAX) ic_px = ICON_MAX;
    ic_scale = size / 24.0f;
    ic_stroke = stroke_width * ic_scale;
    ic_skip = 0; ic_slot = NULL;
    ic_t0 = st_clock ? st_clock() : 0;
    if (ic_key) {
        int st = (int)(ic_stroke * 100 + 0.5f);
        icache_t *e = &icache[(ic_key * 2654435761u + (unsigned)ic_layer * 40503u) % IC_CACHE];
        ic_slot = e;
        if (e->cov && e->key == ic_key && e->layer == ic_layer && e->px == ic_px && e->stroke100 == st) {
            ic_skip = 1;                          /* shapes are skipped, icon_end draws the copy */
            return;
        }
    }
    memset(cov, 0, sizeof cov);
}

static void cov_max(int i, int j, float a)
{
    if (ic_skip) return;
    unsigned char v;
    if (i < 0 || j < 0 || i >= ic_px || j >= ic_px || a <= 0) return;
    v = (unsigned char)(clampf(a, 0, 1) * 255.0f + 0.5f);
    if (v > cov[j * ICON_MAX + i]) cov[j * ICON_MAX + i] = v;
}

/* local pixel coordinates: grid unit -> px inside the icon box (1 px margin) */
#define LX(v) ((v) * ic_scale + 1.0f)
#define LY(v) ((v) * ic_scale + 1.0f)

void icon_line(float x0, float y0, float x1, float y1)
{
    if (ic_skip) return;
    {
    float ax = LX(x0), ay = LY(y0), bx = LX(x1), by = LY(y1), hw = ic_stroke / 2;
    float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
    int i, j;
    int i0 = (int)floorf((ax < bx ? ax : bx) - hw - 1), i1 = (int)ceilf((ax > bx ? ax : bx) + hw + 1);
    int j0 = (int)floorf((ay < by ? ay : by) - hw - 1), j1 = (int)ceilf((ay > by ? ay : by) + hw + 1);
    for (j = j0; j <= j1; j++)
        for (i = i0; i <= i1; i++) {
            float px = i + 0.5f, py = j + 0.5f, t, qx, qy;
            t = len2 > 0 ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0;
            t = clampf(t, 0, 1);
            qx = px - (ax + t * dx); qy = py - (ay + t * dy);
            cov_max(i, j, hw - sqrtf(qx * qx + qy * qy) + 0.5f);   /* round caps and joins */
        }
    }
}

void icon_polyline(const float *xy, int n)
{
    int k;
    for (k = 0; k + 1 < n; k++)
        icon_line(xy[2 * k], xy[2 * k + 1], xy[2 * k + 2], xy[2 * k + 3]);
}

void icon_ring(float cx, float cy, float r)
{
    if (ic_skip) return;
    {
    float lx = LX(cx), ly = LY(cy), lr = r * ic_scale, hw = ic_stroke / 2;
    int i, j;
    for (j = (int)(ly - lr - hw - 2); j <= (int)(ly + lr + hw + 2); j++)
        for (i = (int)(lx - lr - hw - 2); i <= (int)(lx + lr + hw + 2); i++) {
            float dx = i + 0.5f - lx, dy = j + 0.5f - ly;
            cov_max(i, j, hw - fabsf(sqrtf(dx * dx + dy * dy) - lr) + 0.5f);
        }
    }
}

void icon_arc(float cx, float cy, float r, float a0, float a1)
{
    int k, steps = 16;
    float pts[2 * 17];
    if (ic_skip) return;
    for (k = 0; k <= steps; k++) {
        float a = (a0 + (a1 - a0) * k / steps) * 3.14159265f / 180.0f;
        pts[2 * k] = cx + r * cosf(a);
        pts[2 * k + 1] = cy + r * sinf(a);
    }
    icon_polyline(pts, steps + 1);
}

void icon_rect_stroke(float x, float y, float w, float h, float r)
{
    if (r <= 0) {
        float p[10] = { x, y, x + w, y, x + w, y + h, x, y + h, x, y };
        icon_polyline(p, 5);
        return;
    }
    icon_line(x + r, y, x + w - r, y);
    icon_line(x + w, y + r, x + w, y + h - r);
    icon_line(x + w - r, y + h, x + r, y + h);
    icon_line(x, y + h - r, x, y + r);
    icon_arc(x + w - r, y + r, r, -90, 0);
    icon_arc(x + w - r, y + h - r, r, 0, 90);
    icon_arc(x + r, y + h - r, r, 90, 180);
    icon_arc(x + r, y + r, r, 180, 270);
}

/* even-odd fill, 4 x 4 samples per pixel as before, but by scanline: per sample row the crossings
 * of the edges, then whole spans. (It used to test every sample against every edge in software
 * floating point: the car arrow alone took ~170 ms of each navigation frame on the unit.) */
void icon_fill_poly(const float *xy, int n)
{
    int row, j, k;
    unsigned char hits[ICON_MAX];
    int X[24], Y[24];                       /* 1/1024 px */
    if (ic_skip || n < 3 || n > 24) return;
    for (k = 0; k < n; k++) { X[k] = (int)(LX(xy[2 * k]) * 1024); Y[k] = (int)(LY(xy[2 * k + 1]) * 1024); }
    for (j = 0; j < ic_px; j++) {
        int any = 0, i;
        memset(hits, 0, sizeof hits);
        for (row = 0; row < 4; row++) {
            int py = j * 1024 + 128 + row * 256, xs[24], nx = 0, l, q;
            for (k = 0, l = n - 1; k < n; l = k++)
                if ((Y[k] > py) != (Y[l] > py)) {
                    int x = X[k] + (int)((long long)(X[l] - X[k]) * (py - Y[k]) / (Y[l] - Y[k]));
                    for (q = nx++; q > 0 && xs[q - 1] > x; q--) xs[q] = xs[q - 1];
                    xs[q] = x;
                }
            for (q = 0; q + 1 < nx; q += 2) {     /* samples at 128 + 256 m inside [xs, xs + 1) */
                int m0 = (xs[q] - 128 + 255) >> 8, m1 = (xs[q + 1] - 128 + 255) >> 8, m;
                if (m0 < 0) m0 = 0;
                if (m1 > ic_px * 4) m1 = ic_px * 4;
                for (m = m0; m < m1; m++) { hits[m >> 2]++; any = 1; }
            }
        }
        if (any)
            for (i = 0; i < ic_px; i++)
                if (hits[i]) {
                    int v = (hits[i] * 255 + 8) / 16;
                    if (v > cov[j * ICON_MAX + i]) cov[j * ICON_MAX + i] = (unsigned char)v;
                }
    }
}

void icon_fill_rect(float x, float y, float w, float h)
{
    float p[8] = { x, y, x + w, y, x + w, y + h, x, y + h };
    icon_fill_poly(p, 4);
}

void icon_fill_circle(float cx, float cy, float r)
{
    float lx = LX(cx), ly = LY(cy), lr = r * ic_scale;
    int i, j;
    if (ic_skip) return;
    for (j = 0; j < ic_px; j++)
        for (i = 0; i < ic_px; i++) {
            float dx = i + 0.5f - lx, dy = j + 0.5f - ly;
            cov_max(i, j, lr - sqrtf(dx * dx + dy * dy) + 0.5f);
        }
}

void icon_end(color_t c)
{
    c = gfx_th(c);
    int i, j, ox = (int)floorf(ic_x) - 1, oy = (int)floorf(ic_y) - 1;
    if (ic_skip && ic_slot) {                    /* cached: blend the stored coverage */
        const unsigned char *s = ic_slot->cov;
        for (j = 0; j < ic_px; j++)
            for (i = 0; i < ic_px; i++)
                if (s[j * ic_px + i]) blend8(ox + i, oy + j, c, s[j * ic_px + i]);
    } else {
        for (j = 0; j < ic_px; j++)
            for (i = 0; i < ic_px; i++)
                if (cov[j * ICON_MAX + i]) blend8(ox + i, oy + j, c, cov[j * ICON_MAX + i]);
        if (ic_key && ic_slot) {                 /* keep it */
            unsigned char *copy = (unsigned char *)malloc((size_t)(ic_px * ic_px));
            if (copy) {
                for (j = 0; j < ic_px; j++) memcpy(copy + j * ic_px, cov + j * ICON_MAX, (size_t)ic_px);
                free(ic_slot->cov);
                ic_slot->cov = copy; ic_slot->key = ic_key; ic_slot->layer = ic_layer;
                ic_slot->px = ic_px; ic_slot->stroke100 = (int)(ic_stroke * 100 + 0.5f);
            }
        }
    }
    ic_skip = 0; ic_slot = NULL;
    ic_layer++;
    if (st_clock) st_ms[ST_ICON] += st_clock() - ic_t0;
    st_n[ST_ICON]++;
}
