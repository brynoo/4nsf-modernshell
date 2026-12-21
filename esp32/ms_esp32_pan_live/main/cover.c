/* cover - see cover.h. The transform of a baseline JPEG, 4:2:0; the numbers are packed by coverpack.h instead of Huffman codes.
 * Needs about 16 KB while it works (side 200), the decoder 3 KB more. */
#include "cover.h"
#include "coverpack.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Brightness has `side` columns, the two colours half of that; the three lie side by side in one line: 2 * side values.
 * Every new pixel is the exact average of what it covers, also when the sizes do not divide (300 -> 200): a source pixel is
 * as wide as the new line, a new one `s`; one that lies across a border counts for both by its share. */
typedef struct {
    cp_t p;                                     /* the packer */
    unsigned char q[2][64];
    float c[8][8];                              /* cosine table of the transform */
    int side, wide, s;                          /* new size; with the padding to full 16-pixel blocks; source square */
    unsigned char *strip;                       /* 16 source lines, already at the new width */
    struct { int to, need; unsigned sum[3]; int cto, cneed; } at[16];       /* how far each of them is */
    unsigned *sum;                              /* lines added up for the next new one */
    int left, cleft;                            /* what it still needs: brightness, colours */
    unsigned char *lines;                       /* 16 new lines of brightness, then 8 of each colour */
    int line, cline;                            /* new lines so far */
} pic_t;

static void block(pic_t *j, const float *px, int comp, int col, int half)      /* 64 values around 0 */
{
    float t[64], s;
    short a[64];
    int x, y, u, v, k;
    const unsigned char *q = j->q[comp > 0];
    for (y = 0; y < 8; y++) for (u = 0; u < 8; u++) { for (s = 0, x = 0; x < 8; x++) s += px[y * 8 + x] * j->c[u][x]; t[y * 8 + u] = s; }
    for (k = 0; k < 64; k++) {
        int n;
        u = cp_zigzag[k] & 7; v = cp_zigzag[k] >> 3;
        for (s = 0, y = 0; y < 8; y++) s += t[y * 8 + u] * j->c[v][y];
        s /= q[cp_zigzag[k]];
        n = (int)((s < 0 ? -s : s) + (k > 9 ? 0.40f : 0.5f));      /* fine details only when clearly there: hardly visible, many bytes */
        a[k] = (short)(n > 1023 ? (s < 0 ? -1023 : 1023) : s < 0 ? -n : n);
    }
    cp_block(&j->p, comp, col, half, a);
}

static void sixteen_lines(pic_t *j)
{
    int bx, k, x, y;
    float b[64];
    for (bx = 0; bx < j->wide / 16; bx++) for (k = 0; k < 6; k++) {
        const unsigned char *p = k < 4 ? j->lines + (k >> 1) * 8 * j->wide + bx * 16 + (k & 1) * 8
                                       : j->lines + 16 * j->wide + (k - 4) * 4 * j->wide + bx * 8;
        int step = k < 4 ? j->wide : j->wide / 2;
        for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) b[y * 8 + x] = (float)p[y * step + x] - 128;
        block(j, b, k < 4 ? 0 : k - 3, k < 4 ? 2 * bx + (k & 1) : bx, k < 4 ? k >> 1 : 0);
    }
}

/* adds a line of n values, `size` high, to sum; a finished new line goes to out[] and is filled up to `wide` */
static int add_line(pic_t *j, const unsigned char *v, unsigned *sum, int n, int size, int *left, unsigned char *out, int wide)
{
    int x, part = *left < size ? *left : size, rest = size - part;
    for (x = 0; x < n; x++) sum[x] += v[x] * (unsigned)part;
    if ((*left -= part)) return 0;
    for (x = 0; x < n; x++) { out[x] = (unsigned char)((sum[x] + j->s / 2) / j->s); sum[x] = v[x] * (unsigned)rest; }
    for (; x < wide; x++) out[x] = out[n - 1];
    *left = j->s - rest;
    return 1;
}

static void line_ready(pic_t *j, const unsigned char *v)           /* a source line is complete */
{
    int k, half = j->side / 2, left = j->cleft;
    unsigned char *c = j->lines + 16 * j->wide + (j->cline & 7) * (j->wide / 2);
    for (k = 0; k < 2; k++) {
        left = j->cleft;
        j->cline += add_line(j, v + j->side + k * half, j->sum + j->side + k * half, half, half, &left, c + k * 4 * j->wide, j->wide / 2) && k;
    }
    j->cleft = left;
    if (add_line(j, v, j->sum, j->side, j->side, &j->left, j->lines + (j->line & 15) * j->wide, j->wide) && !(++j->line & 15)) sixteen_lines(j);
}

static int piece(void *arg, int x, int y, int n, int w, int h, const unsigned char *rgb)
{
    pic_t *j = arg;
    int s = w < h ? w : h, half = j->side / 2, k, slot = y & 15;       /* the middle square */
    unsigned char *out = j->strip + slot * 2 * j->side;
    if (!j->s) {
        if (s < j->side || s > 1024) return 0;                         /* already smaller */
        j->s = j->left = j->cleft = s;
        for (k = 0; k < 16; k++) j->at[k].need = j->at[k].cneed = s;
    }
    x -= (w - s) / 2; y -= (h - s) / 2;
    if (y < 0 || y >= s) return 1;
    for (; n > 0; n--, x++, rgb += 3) {
        int r = rgb[0], g = rgb[1], b = rgb[2], v[3], part, rest;
        if (x < 0 || x >= s) continue;
        v[0] = (77 * r + 150 * g + 29 * b + 128) >> 8;
        v[1] = (32896 - 43 * r - 85 * g + 128 * b) >> 8;
        v[2] = (32896 + 128 * r - 107 * g - 21 * b) >> 8;
        part = j->at[slot].need < j->side ? j->at[slot].need : j->side; rest = j->side - part;
        j->at[slot].sum[0] += v[0] * part;
        if (!(j->at[slot].need -= part)) {
            out[j->at[slot].to++] = (unsigned char)((j->at[slot].sum[0] + s / 2) / s);
            j->at[slot].sum[0] = v[0] * rest; j->at[slot].need = s - rest;
        }
        part = j->at[slot].cneed < half ? j->at[slot].cneed : half; rest = half - part;
        for (k = 1; k < 3; k++) j->at[slot].sum[k] += (v[k] > 255 ? 255 : v[k]) * part;
        if (!(j->at[slot].cneed -= part)) {
            for (k = 1; k < 3; k++) {
                out[j->side + (k - 1) * half + j->at[slot].cto] = (unsigned char)((j->at[slot].sum[k] + s / 2) / s);
                j->at[slot].sum[k] = (v[k] > 255 ? 255 : v[k]) * rest;
            }
            j->at[slot].cto++; j->at[slot].cneed = s - rest;
        }
        if (x == s - 1) {
            memset(&j->at[slot], 0, sizeof j->at[slot]);
            j->at[slot].need = j->at[slot].cneed = s;
            line_ready(j, out);
        }
    }
    return !j->p.c.over;
}

int cover_shrink(cover_read_t read, int side, int quality, unsigned char *out, int max)
{
    pic_t *j = calloc(1, sizeof *j);
    int k, t, n = 0, x;
    if (!j) return 0;
    j->side = side; j->wide = (side + 15) / 16 * 16;
    j->strip = malloc(32 * side); j->sum = calloc(2 * side, sizeof *j->sum); j->lines = malloc(24 * j->wide);
    if (j->strip && j->sum && j->lines && max > 8) {
        cp_quant(quality, j->q);
        for (k = 0; k < 8; k++) for (t = 0; t < 8; t++)
            j->c[k][t] = (k ? 0.5f : 0.35355339f) * cosf((2 * t + 1) * k * 3.14159265f / 16);
        out[0] = 'C'; out[1] = (unsigned char)(side / 4); out[2] = (unsigned char)quality;
        cp_start(&j->p); cp_open(&j->p.c, out + 3, max - 3, 1);
        if (cover_decode(read, piece, j) && j->line == side && j->cline == side / 2) {
            if (side & 15) {                                       /* fill the last 16 lines with the bottom one */
                for (k = side & 15; k < 16; k++) memcpy(j->lines + k * j->wide, j->lines + ((side & 15) - 1) * j->wide, j->wide);
                for (t = 0; t < 2; t++) for (k = side / 2 & 7; k < 8; k++) {
                    unsigned char *c = j->lines + (16 + 4 * t) * j->wide;
                    for (x = 0; x < j->wide / 2; x++) c[k * (j->wide / 2) + x] = c[((side / 2 & 7) - 1) * (j->wide / 2) + x];
                }
                sixteen_lines(j);
            }
            n = cp_close(&j->p.c);
            if (n) n += 3;
        }
    }
    free(j->strip); free(j->sum); free(j->lines); free(j);
    return n;
}
