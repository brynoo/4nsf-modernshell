/* coverpack - album covers for the slow Bluetooth link: the numbers of a JPEG (4:2:0, standard tables) without its header,
 * coded with an adaptive arithmetic coder that looks at the blocks around. About a third smaller than the same JPEG.
 * The ESP32 packs (cover.c), the Garmin turns it back into a normal JPEG (src/espcover.c) and decodes that.
 *
 * Bytes: 'C', side / 4, quality, then the arithmetic code. Header only: both sides include this file. */
#ifndef COVERPACK_H
#define COVERPACK_H

#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__)
#define CP_FN static __attribute__((unused))
#else
#define CP_FN static
#endif

static const unsigned char cp_zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

CP_FN void cp_quant(int quality, unsigned char q[2][64])         /* natural order */
{
    static const unsigned char luma[64] = {
        16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
        18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99 };
    static const unsigned char chroma[16] = { 17, 18, 24, 47, 18, 21, 26, 66, 24, 26, 56, 99, 47, 66, 99, 99 };   /* the rest is 99 */
    int scale = quality < 50 ? 5000 / (quality < 1 ? 1 : quality) : 200 - 2 * quality, k, t;
    for (k = 0; k < 64; k++) for (t = 0; t < 2; t++) {
        int v = !t ? luma[k] : (k & 7) < 4 && k < 32 ? chroma[(k >> 3) * 4 + (k & 7)] : 99;
        v = (v * scale + 50) / 100;
        q[t][k] = (unsigned char)(v < 1 ? 1 : v > 255 ? 255 : v);
    }
}

/* ---------------------------------------------------------------- the coder: bit by bit, each with its own estimate */

typedef struct { unsigned short a, b; } cp_bit_t;               /* chance of a 0, learning fast and slowly */

typedef struct {                                                /* the arithmetic coder alone (also used by linepack.h) */
    unsigned char *p; int n, max, over, writing;                /* packed bytes */
    unsigned long long low; unsigned range, code, held; int waiting, started;
} cp_code_t;

typedef struct {
    cp_code_t c;
    cp_bit_t last[2][6][7], last_low[2][7], zero[2][10][3][3], more[2][10][3], size[2][3][12];
    cp_bit_t dc_zero[2][3], dc_sign[2][3], dc_size[2][3][12];
    struct { short dc; signed char last, there; } above[3][32], left[3][2];      /* the blocks around, per colour */
} cp_t;

CP_FN void cp_put(cp_code_t *c, unsigned b)
{
    if (!c->started) { c->started = 1; return; }                /* the very first byte is always 0: left out */
    if (c->n < c->max) c->p[c->n++] = (unsigned char)b; else c->over = 1;
}

CP_FN void cp_shift(cp_code_t *c)
{
    if ((unsigned)c->low < 0xFF000000u || c->low >> 32) {
        unsigned carry = (unsigned)(c->low >> 32), b = c->held;
        for (; c->waiting; c->waiting--, b = 0xFF) cp_put(c, b + carry);
        c->held = (unsigned)c->low >> 24;
    }
    c->waiting++;
    c->low = (c->low & 0x00FFFFFF) << 8;
}

CP_FN int cp_code(cp_code_t *c, unsigned chance, int bit)             /* writes `bit`, or reads and returns it */
{
    unsigned part = (c->range >> 16) * chance;
    if (!c->writing) bit = c->code >= part;
    if (!bit) c->range = part;
    else { c->range -= part; if (c->writing) c->low += part; else c->code -= part; }
    while (c->range < 1u << 24) {
        c->range <<= 8;
        if (c->writing) cp_shift(c);
        else { c->code = c->code << 8 | (c->n < c->max ? c->p[c->n] : 0); c->n++; }
    }
    return bit;
}

CP_FN void cp_open(cp_code_t *c, unsigned char *p, int max, int writing)
{
    memset(c, 0, sizeof *c);
    c->p = p; c->max = max; c->writing = writing; c->range = 0xFFFFFFFFu; c->waiting = 1;
    if (!writing) for (; c->n < 4; c->n++) c->code = c->code << 8 | (c->n < max ? p[c->n] : 0);
}

CP_FN int cp_close(cp_code_t *c)                                 /* bytes written, 0 = no room */
{
    int k;
    for (k = 31; k > 0; k--) {                                  /* the roundest number that is still inside */
        unsigned long long v = (c->low + (1ull << k) - 1) >> k << k;
        if (v < c->low + c->range) { c->low = v; break; }
    }
    for (k = 0; k < 5; k++) cp_shift(c);
    while (c->n > 1 && !c->p[c->n - 1]) c->n--;                 /* the reader goes on with zeros */
    return c->over ? 0 : c->n;
}

CP_FN int cp_bit(cp_t *c, cp_bit_t *m, int bit)
{
    bit = cp_code(&c->c, ((unsigned)m->a + m->b) >> 1, bit);
    if (!bit) { m->a = (unsigned short)(m->a + ((65280 - m->a) >> 4)); m->b = (unsigned short)(m->b + ((65280 - m->b) >> 6)); }
    else { m->a = (unsigned short)(m->a - ((m->a - 256) >> 4)); m->b = (unsigned short)(m->b - ((m->b - 256) >> 6)); }
    return bit;
}

CP_FN int cp_size(int v) { int n = 0; while (v) { n++; v >>= 1; } return n; }

CP_FN int cp_low(cp_t *c, int v, int n)                          /* n plain bits */
{
    int r = 0;
    while (n-- > 0) r = r << 1 | cp_code(&c->c, 32768, v >> n & 1);
    return r;
}

CP_FN int cp_num(cp_t *c, cp_bit_t *m, int v)                    /* 0 .. 2046: how many bits first, then the bits */
{
    int want = v > 0 ? cp_size(v + 1) - 1 : 0, n = 0;
    while (n < 11 && cp_bit(c, m + n, n < want)) n++;
    return (1 << n | cp_low(c, v > 0 ? v + 1 : 0, n)) - 1;
}

CP_FN void cp_start(cp_t *c)                                     /* c: zeros */
{
    cp_bit_t *m = &c->last[0][0][0], *e = &c->dc_size[1][2][11];
    for (; m <= e; m++) m->a = m->b = 32768;
}

/* One block, writing or reading. comp 0..2, col: its column among the blocks of this colour, half: lower blocks of a pair of
 * rows (brightness only). a: 64 values in zigzag order. */
CP_FN void cp_block(cp_t *c, int comp, int col, int half, short a[64])
{
    int t = comp > 0, k, last = 0, big = 0, n, around, near2 = 0, guess = 0, cls = 2, d, v, l = 0, u = 0;
    if (!col) c->left[comp][half].there = 0;
    if (c->left[comp][half].there) { guess = c->left[comp][half].dc; l = c->left[comp][half].last; }
    if (c->above[comp][col].there) {
        d = c->above[comp][col].dc; u = c->above[comp][col].last;
        if (c->left[comp][half].there) { cls = abs(d - guess); cls = cls <= 2 ? 0 : cls <= 12 ? 1 : 2; guess = (guess + d) >> 1; }
        else { guess = d; l = u; }
    } else u = l;
    around = cp_size(l) + cp_size(u);                           /* 0 .. 12: how much detail there is */
    around = around < 1 ? 0 : around > 9 ? 5 : (around + 1) >> 1;
    /* the average brightness */
    d = c->c.writing ? a[0] - guess : 0;
    if (cp_bit(c, &c->dc_zero[t][cls], d != 0)) {
        v = cp_bit(c, &c->dc_sign[t][cls], d < 0);
        n = cp_num(c, c->dc_size[t][cls], abs(d) - 1) + 1;
        d = v ? -n : n;
    } else d = 0;
    a[0] = (short)(guess + d);
    /* where the details end */
    if (c->c.writing) { for (last = 63; last && !a[last]; last--) { } } else memset(a + 1, 0, 63 * sizeof a[0]);
    v = cp_size(last); n = 0;
    while (n < 6 && cp_bit(c, &c->last[t][around][n], n < v)) n++;
    if (n > 1) {
        v = 1 << 1 | cp_bit(c, &c->last_low[t][n], last >> (n - 2) & 1);
        last = v << (n - 2) | cp_low(c, last, n - 2);
    } else last = n;
    /* the details, from the finest one */
    for (k = last; k > 0; k--) {
        int band = k < 3 ? k - 1 : k < 6 ? 2 : k < 10 ? 3 : k < 15 ? 4 : k < 21 ? 5 : k < 28 ? 6 : k < 36 ? 7 : k < 45 ? 8 : 9;
        int recent = (near2 & 1) + (near2 >> 1 & 1);
        v = a[k];
        if (k < last && !cp_bit(c, &c->zero[t][band][recent][around >> 1], v != 0)) { near2 = near2 << 1 & 2; continue; }
        near2 = (near2 << 1 & 2) | 1;
        n = 1;
        if (cp_bit(c, &c->more[t][band][big > 2 ? 2 : big], abs(v) > 1)) { n = 2 + cp_num(c, c->size[t][k < 3 ? 0 : k < 10 ? 1 : 2], abs(v) - 2); big++; }
        a[k] = (short)(cp_code(&c->c, 32768, v < 0) ? -n : n);
    }
    c->left[comp][half].dc = c->above[comp][col].dc = a[0];
    c->left[comp][half].last = c->above[comp][col].last = (signed char)last;
    c->left[comp][half].there = c->above[comp][col].there = 1;
}

/* ---------------------------------------------------------------- back to a JPEG (standard Huffman tables) */

typedef struct {
    unsigned char *out; int n, max; unsigned bits; int have, dc[3];
    unsigned short dc_code[12], ac_code[256]; unsigned char dc_len[12], ac_len[256];
} cp_jpg_t;

CP_FN void cp_jbyte(cp_jpg_t *j, int b) { if (j->n < j->max) j->out[j->n] = (unsigned char)b; j->n++; }

CP_FN void cp_jbits(cp_jpg_t *j, unsigned v, int n)
{
    j->bits = j->bits << n | (v & ((1u << n) - 1));
    for (j->have += n; j->have >= 8; j->have -= 8) {
        int b = j->bits >> (j->have - 8) & 255;
        cp_jbyte(j, b);
        if (b == 255) cp_jbyte(j, 0);
    }
}

CP_FN void cp_jblock(cp_jpg_t *j, int comp, const short a[64])
{
    int k, run = 0, d = a[0] - j->dc[comp], n = cp_size(abs(d));
    j->dc[comp] = a[0];
    cp_jbits(j, j->dc_code[n], j->dc_len[n]);
    if (n) cp_jbits(j, (unsigned)(d < 0 ? d - 1 : d), n);
    for (k = 1; k < 64; k++) {
        int v = a[k];
        if (!v) { run++; continue; }
        for (; run > 15; run -= 16) cp_jbits(j, j->ac_code[0xF0], j->ac_len[0xF0]);
        n = cp_size(abs(v));
        cp_jbits(j, j->ac_code[run << 4 | n], j->ac_len[run << 4 | n]);
        cp_jbits(j, (unsigned)(v < 0 ? v - 1 : v), n);
        run = 0;
    }
    if (run) cp_jbits(j, j->ac_code[0], j->ac_len[0]);
}

CP_FN void cp_jtable(cp_jpg_t *j, int id, const unsigned char *bits, const unsigned char *vals, int count, unsigned short *code, unsigned char *len)
{
    int l, k, c = 0, at = 0;
    cp_jbyte(j, 0xFF); cp_jbyte(j, 0xC4); cp_jbyte(j, 0); cp_jbyte(j, 19 + count); cp_jbyte(j, id);
    for (k = 0; k < 16; k++) cp_jbyte(j, bits[k]);
    for (k = 0; k < count; k++) cp_jbyte(j, vals[k]);
    for (l = 0; l < 16; l++, c <<= 1)
        for (k = 0; k < bits[l]; k++) { code[vals[at]] = (unsigned short)c++; len[vals[at++]] = (unsigned char)(l + 1); }
}

/* bytes of the JPEG in out, 0 = broken or too big */
CP_FN int cp_to_jpeg(const unsigned char *in, int n, unsigned char *out, int max)
{
    static const unsigned char dc_bits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
    static const unsigned char dc_vals[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
    static const unsigned char ac_bits[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D };
    static const unsigned char ac_vals[162] = {
        0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
        0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18,
        0x19, 0x1A, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
        0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75,
        0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
        0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3,
        0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5,
        0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA };
    static const unsigned char head[20] = { 0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
    static const unsigned char scan[14] = { 0xFF, 0xDA, 0, 12, 3, 1, 0, 2, 0, 3, 0, 0, 63, 0 };
    unsigned char q[2][64], frame[19] = { 0xFF, 0xC0, 0, 17, 8, 0, 0, 0, 0, 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1 };
    cp_t *c;
    cp_jpg_t *j;
    short a[64];
    int k, t, side, x, y, mcu, ok = 0;
    if (n < 4 || in[0] != 'C' || in[1] < 4 || in[1] > 64 || in[2] < 1 || in[2] > 99) return 0;
    side = 4 * in[1]; mcu = (side + 15) / 16;
    c = (cp_t *)calloc(1, sizeof *c); j = (cp_jpg_t *)calloc(1, sizeof *j);
    if (c && j) {
        j->out = out; j->max = max;
        cp_quant(in[2], q);
        for (k = 0; k < 20; k++) cp_jbyte(j, head[k]);
        for (t = 0; t < 2; t++) {
            cp_jbyte(j, 0xFF); cp_jbyte(j, 0xDB); cp_jbyte(j, 0); cp_jbyte(j, 67); cp_jbyte(j, t);
            for (k = 0; k < 64; k++) cp_jbyte(j, q[t][cp_zigzag[k]]);
        }
        frame[5] = frame[7] = (unsigned char)(side >> 8); frame[6] = frame[8] = (unsigned char)side;
        for (k = 0; k < 19; k++) cp_jbyte(j, frame[k]);
        cp_jtable(j, 0x00, dc_bits, dc_vals, 12, j->dc_code, j->dc_len);
        cp_jtable(j, 0x10, ac_bits, ac_vals, 162, j->ac_code, j->ac_len);
        for (k = 0; k < 14; k++) cp_jbyte(j, scan[k]);
        cp_start(c); cp_open(&c->c, (unsigned char *)in + 3, n - 3, 0);
        for (y = ok = 1; y <= mcu && ok; y++) for (x = 0; x < mcu && ok; x++) for (k = 0; k < 6 && ok; k++) {
            cp_block(c, k < 4 ? 0 : k - 3, k < 4 ? 2 * x + (k & 1) : x, k < 4 ? k >> 1 : 0, a);
            for (t = 0; t < 64; t++) if (a[t] > (t ? 1023 : 1100) || a[t] < (t ? -1023 : -1100)) ok = 0;      /* damaged data */
            if (ok) cp_jblock(j, k < 4 ? 0 : k - 3, a);
        }
        cp_jbits(j, 0x7F, 7);
        cp_jbyte(j, 0xFF); cp_jbyte(j, 0xD9);
        ok = ok && j->n <= max ? j->n : 0;
    }
    free(c); free(j);
    return ok;
}
#endif
