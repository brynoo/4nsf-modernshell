/* inflate - see inflate.h. A small raw-DEFLATE (RFC 1951) decoder for blocks that are inflated
 * whole into a buffer of known size (the map pages).
 *
 * Codes up to FAST bits are decoded with one table look-up; longer (rare) ones canonically, bit by
 * bit. The first version decoded every code bit by bit: on the unit one 32 KB map page took
 * 30-40 ms (log 2026-12-16: 143 pages, 4.5 s), which made the map stall at every new page. */
#include "inflate.h"

#include <string.h>

#define MAXBITS   15
#define MAXLCODES 288
#define MAXDCODES 32
#define FAST      9

typedef struct {
    const uint8_t *in, *end;
    uint32_t buf;
    int cnt;                            /* bits in buf; may run on zeros past the end ... */
    int over;                           /* ... this many bytes of them */
    uint8_t *out;
    unsigned out_len, out_pos;
} st_t;

typedef struct {
    uint16_t fast[1 << FAST];           /* symbol << 4 | length, 0 = longer code or none */
    uint16_t count[MAXBITS + 1];
    uint16_t symbol[MAXLCODES];
} huff_t;

/* at least 25 bits in the buffer */
#define NEED(s) do { while ((s)->cnt <= 24) { \
        if ((s)->in < (s)->end) (s)->buf |= (uint32_t)*(s)->in++ << (s)->cnt; else (s)->over++; \
        (s)->cnt += 8; } } while (0)
#define DROP(s, n) do { (s)->buf >>= (n); (s)->cnt -= (n); } while (0)
/* read past the end of the input: more zero bytes used up than are still waiting in the buffer */
#define PAST(s) ((s)->over * 8 > (s)->cnt)

static unsigned bits(st_t *s, int n)
{
    unsigned v;
    NEED(s);
    v = s->buf & ((1u << n) - 1);
    DROP(s, n);
    return v;
}

static int construct(huff_t *h, const uint8_t *length, int n)
{
    uint16_t offs[MAXBITS + 2], next[MAXBITS + 2];
    int sym, len, left = 1, code = 0;
    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    for (sym = 0; sym < n; sym++) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;
    for (len = 1; len <= MAXBITS; len++) {
        left = (left << 1) - h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (len = 1; len < MAXBITS; len++) offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (len = 1; len <= MAXBITS; len++) {
        next[len] = (uint16_t)code;
        code = (code + h->count[len]) << 1;
    }
    for (sym = 0; sym < n; sym++) {
        int l = length[sym], k, rev = 0, c;
        if (!l) continue;
        h->symbol[offs[l]++] = (uint16_t)sym;
        c = next[l]++;
        if (l > FAST) continue;
        for (k = 0; k < l; k++) rev |= ((c >> k) & 1) << (l - 1 - k);      /* sent with the first bit lowest */
        for (; rev < 1 << FAST; rev += 1 << l) h->fast[rev] = (uint16_t)(sym << 4 | l);
    }
    return left;
}

/* the next symbol; needs 15 bits in the buffer */
static int decode_long(st_t *s, const huff_t *h)
{
    int code = 0, first = 0, index = 0, len;
    uint32_t b = s->buf;
    for (len = 1; len <= MAXBITS; len++) {
        int count = h->count[len];
        code |= (int)(b & 1); b >>= 1;
        if (code - count < first) { DROP(s, len); return h->symbol[index + (code - first)]; }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}
static int decode(st_t *s, const huff_t *h)
{
    unsigned f = h->fast[s->buf & ((1 << FAST) - 1)];
    if (f) { DROP(s, (int)(f & 15)); return (int)(f >> 4); }
    return decode_long(s, h);
}

static const uint16_t LBASE[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t LEXT[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                  3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t DBASE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                    8193, 12289, 16385, 24577 };
static const uint8_t DEXT[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                  7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int codes(st_t *s, const huff_t *lc, const huff_t *dc)
{
    uint8_t *out = s->out, *o = out + s->out_pos, *oend = out + s->out_len;
    for (;;) {
        int sym;
        NEED(s);
        sym = decode(s, lc);
        if (sym < 256) {
            if (sym < 0 || o >= oend) return 1;
            *o++ = (uint8_t)sym;
            continue;
        }
        if (sym == 256) { s->out_pos = (unsigned)(o - out); return PAST(s); }
        sym -= 257;
        if (sym >= 29) return 1;
        {
            unsigned len = LBASE[sym], dist;
            const uint8_t *from;
            if (LEXT[sym]) { len += s->buf & ((1u << LEXT[sym]) - 1); DROP(s, LEXT[sym]); }
            NEED(s);
            sym = decode(s, dc);
            if (sym < 0 || sym >= 30) return 1;
            dist = DBASE[sym];
            if (DEXT[sym]) { NEED(s); dist += s->buf & ((1u << DEXT[sym]) - 1); DROP(s, DEXT[sym]); }
            if (dist > (unsigned)(o - out) || len > (unsigned)(oend - o) || PAST(s)) return 1;
            from = o - dist;
            do *o++ = *from++; while (--len);            /* overlapping copies are the point */
        }
    }
}

static int stored(st_t *s)
{
    unsigned len, inv, k;
    DROP(s, s->cnt & 7);                                 /* to the byte boundary */
    len = bits(s, 16); inv = bits(s, 16);
    if (len != (~inv & 0xFFFF) || len > s->out_len - s->out_pos) return 1;
    for (k = 0; k < len && s->cnt >= 8; k++) { s->out[s->out_pos++] = (uint8_t)s->buf; DROP(s, 8); }
    if (PAST(s) || (unsigned)(s->end - s->in) < len - k) return 1;
    memcpy(s->out + s->out_pos, s->in, len - k);
    s->in += len - k; s->out_pos += len - k;
    return 0;
}

static int fixed(st_t *s)
{
    huff_t lc, dc;
    uint8_t length[288];
    int k;
    for (k = 0; k < 144; k++) length[k] = 8;
    for (; k < 256; k++) length[k] = 9;
    for (; k < 280; k++) length[k] = 7;
    for (; k < 288; k++) length[k] = 8;
    construct(&lc, length, 288);
    for (k = 0; k < 30; k++) length[k] = 5;
    construct(&dc, length, 30);
    return codes(s, &lc, &dc);
}

static int dynamic(st_t *s)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t length[MAXLCODES + MAXDCODES];
    huff_t lc, dc;
    int nlen, ndist, ncode, index, err;
    nlen = (int)bits(s, 5) + 257;
    ndist = (int)bits(s, 5) + 1;
    ncode = (int)bits(s, 4) + 4;
    if (nlen > 286 || ndist > 30) return 1;
    for (index = 0; index < ncode; index++) length[order[index]] = (uint8_t)bits(s, 3);
    for (; index < 19; index++) length[order[index]] = 0;
    if (PAST(s) || construct(&lc, length, 19) != 0) return 1;
    index = 0;
    while (index < nlen + ndist) {
        int sym, len = 0, rep;
        NEED(s);
        sym = decode(s, &lc);
        if (sym < 0 || PAST(s)) return 1;
        if (sym < 16) { length[index++] = (uint8_t)sym; continue; }
        if (sym == 16) {
            if (index == 0) return 1;
            len = length[index - 1];
            rep = 3 + (int)bits(s, 2);
        } else if (sym == 17) rep = 3 + (int)bits(s, 3);
        else rep = 11 + (int)bits(s, 7);
        if (index + rep > nlen + ndist) return 1;
        while (rep--) length[index++] = (uint8_t)len;
    }
    if (length[256] == 0) return 1;
    err = construct(&lc, length, nlen);
    if (err < 0 || (err > 0 && nlen - lc.count[0] != 1)) return 1;
    err = construct(&dc, length + nlen, ndist);
    if (err < 0 || (err > 0 && ndist - dc.count[0] != 1)) return 1;
    return codes(s, &lc, &dc);
}

int inflate_raw(const uint8_t *in, unsigned in_len, uint8_t *out, unsigned out_len)
{
    st_t s;
    unsigned last;
    memset(&s, 0, sizeof s);
    s.in = in; s.end = in + in_len; s.out = out; s.out_len = out_len;
    do {
        unsigned type;
        int r;
        last = bits(&s, 1);
        type = bits(&s, 2);
        r = type == 0 ? stored(&s) : type == 1 ? fixed(&s) : type == 2 ? dynamic(&s) : 1;
        if (r || PAST(&s)) return -1;
    } while (!last);
    return (int)s.out_pos;
}
