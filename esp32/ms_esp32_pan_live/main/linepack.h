/* linepack - the text lines from the ESP32 to the Garmin, packed to about 40 %: Bluetooth brings only 1 KB/s across.
 *
 * Every bit of a letter is guessed from what came before (the letters before it, the word, the kind of line and the field,
 * the same text earlier on) and only the surprise is coded, with the arithmetic coder of coverpack.h. Both sides learn from
 * the same lines, so they always guess the same; `prime` is what they know at the start. Whole numbers only: both
 * processors must calculate exactly the same. 6 KB on each side.
 *
 * On the wire: 1, length, packed line, check byte (exclusive or of the text). Length 0: both start afresh. */
#ifndef LINEPACK_H
#define LINEPACK_H

#include "coverpack.h"

#define LP_BITS 11
#define LP_HIST 2048
#define LP_MARK 1
#define LP_MAX  255                                             /* longest packed line with its check byte */

typedef struct {
    unsigned short tab[1 << LP_BITS];                           /* chance of a 1 (12 bits), how often seen (4 bits) */
    unsigned char hist[LP_HIST];
    int at, from, same;                                         /* hist: next place; the same text earlier, how long already */
    int w[6];                                                   /* how far each guess is trusted */
    unsigned c4, word; int field, type;
} lp_t;

CP_FN int lp_stretch(int p)                                      /* 256 * ln(p / (1 - p)), p in 1/4096 */
{
    static const short lo[64] = { -2047, -2025, -1895, -1808, -1744, -1693, -1650, -1613, -1581, -1552, -1527, -1503, -1482, -1462, -1444, -1427,
        -1411, -1396, -1381, -1368, -1355, -1343, -1331, -1320, -1309, -1299, -1289, -1279, -1270, -1261, -1252, -1244, -1236, -1228, -1221, -1213,
        -1206, -1199, -1192, -1186, -1179, -1173, -1167, -1161, -1155, -1149, -1144, -1138, -1133, -1127, -1122, -1117, -1112, -1107, -1102, -1098,
        -1093, -1088, -1084, -1080, -1075, -1071, -1067, -1063 };
    static const short hi[63] = { -1059, -953, -878, -819, -770, -729, -693, -660, -631, -605, -580, -558, -537, -517, -498, -480, -463, -447, -431,
        -417, -402, -389, -375, -362, -350, -338, -326, -314, -303, -292, -281, -271, -260, -250, -240, -230, -221, -211, -202, -192, -183, -174, -165,
        -157, -148, -139, -131, -122, -114, -105, -97, -89, -81, -72, -64, -56, -48, -40, -32, -24, -16, -8, 0 };
    int k;
    if (p >= 2048) return -lp_stretch(4095 - p);
    if (p < 64) return lo[p];
    p -= 64; k = p >> 5; p &= 31;
    return (hi[k] * (32 - p) + hi[k + 1] * p) / 32;
}

CP_FN int lp_squash(int d)                                       /* the way back */
{
    static const short t[33] = { 1, 2, 3, 6, 10, 16, 27, 45, 73, 120, 194, 310, 488, 747, 1101, 1546, 2047, 2549, 2994, 3348, 3607, 3785, 3901,
        3975, 4022, 4050, 4068, 4079, 4085, 4089, 4092, 4093, 4094 };
    int k;
    if (d > 2047) d = 2047;
    if (d < -2047) d = -2047;
    d += 2048; k = d >> 7; d &= 127;
    return (t[k] * (128 - d) + t[k + 1] * d + 64) >> 7;
}

/* one letter; c != NULL: written to it, or read from it (ch is not used then); returns the letter */
CP_FN int lp_letter(lp_t *l, cp_code_t *c, int ch)
{
    static const unsigned char rate[16] = { 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31, 33 };
    unsigned h[5];
    int k, b, node = 1;
    h[0] = 0x1111u * (unsigned)(l->field + 1) + 77u * (unsigned)l->type;
    h[1] = (l->c4 & 0xFF) * 0x3D4D51CBu + 1;
    h[2] = (l->c4 & 0xFFFF) * 0x9E3779B1u + 2;
    h[3] = (l->c4 & 0xFFFFFF) * 0x2F0B4C47u + 3;
    h[4] = l->word * 0xA5B35705u + (unsigned)l->field * 0x1234567u + 4;
    for (b = 7; b >= 0; b--) {
        unsigned short *p[5];
        int st[6], sum = 0, pr, bit, err;
        for (k = 0; k < 5; k++) {
            unsigned x = h[k] + (unsigned)node * 0x9E3779B1u;
            x ^= x >> 15; x *= 0x85EBCA6Bu; x ^= x >> 13;
            p[k] = &l->tab[x & ((1 << LP_BITS) - 1)];
            st[k] = lp_stretch(*p[k] >> 4);
        }
        st[5] = 0;
        if (l->same) {
            int e = l->hist[l->from];
            if ((e | 256) >> (b + 1) == node) { st[5] = 64 * (l->same > 15 ? 16 : l->same + 1); if (!(e >> b & 1)) st[5] = -st[5]; }
            else l->same = 0;
        }
        for (k = 0; k < 6; k++) sum += st[k] * l->w[k] / 256;
        pr = lp_squash(sum / 256);
        if (pr < 8) pr = 8;
        if (pr > 4088) pr = 4088;
        bit = ch >> b & 1;
        if (c) bit = cp_code(c, 65536u - 16u * (unsigned)pr, bit);
        err = ((bit << 12) - pr) * 7;
        for (k = 0; k < 6; k++) {
            l->w[k] += st[k] * err / 32768;
            if (l->w[k] > 200000) l->w[k] = 200000;
            if (l->w[k] < -200000) l->w[k] = -200000;
        }
        for (k = 0; k < 5; k++) {
            int q = *p[k] >> 4, n = *p[k] & 15;
            q += ((bit ? 4095 : 0) - q) * 2 / rate[n];
            *p[k] = (unsigned short)(q << 4 | (n < 12 ? n + 1 : n));
        }
        node = node * 2 + bit;
    }
    ch = node & 255;
    l->hist[l->at] = (unsigned char)ch;
    l->at = (l->at + 1) % LP_HIST;
    l->c4 = l->c4 << 8 | (unsigned)ch;
    if (l->same) { l->same++; l->from = (l->from + 1) % LP_HIST; }
    else {                                                      /* where were the last three letters before? */
        const unsigned char x = (unsigned char)ch, y = (unsigned char)(l->c4 >> 8), z = (unsigned char)(l->c4 >> 16);
        for (k = 1; k < LP_HIST - 4; k++) {
            int q = (l->at - k + LP_HIST) % LP_HIST;
            if (l->hist[(q + LP_HIST - 1) % LP_HIST] == x && l->hist[(q + LP_HIST - 2) % LP_HIST] == y && l->hist[(q + LP_HIST - 3) % LP_HIST] == z) { l->from = q; l->same = 3; break; }
        }
    }
    if (ch == '\n') l->field = l->type = 0;
    else if (ch == ',') l->field++;
    else if (!l->field && !l->type) l->type = ch;
    k = ch | 32;
    l->word = (k >= 'a' && k <= 'z') || ch > 127 ? l->word * 271 + (unsigned)k + 1 : 0;
    return ch;
}

CP_FN void lp_start(lp_t *l)
{
    static const char prime[] =
        "ESP,pan-1.5,1,1,-60,100,Strom-an,172.20.10.4\n" "TIME,1790000000\n" "WX,12.5,3,Bedeckt\n"
        "TRF,1,16,53.07512,8.80743,1,4,A1,Stau 1%2C2 km: Kreuz Nord - S\303\274d,53.07623,8.80854,1200\n"
        "TRF,2,16,53.06432,8.81234,2,0,B6,Baustelle: Hauptstra\303\237e - Bahnhofstra\303\237e,53.06567,8.81345,450\n"
        "TRF,3,16,53.05567,8.82456,8,0,,Blitzer: Stra\303\237e,53.05567,8.82456,0\n"
        "NOW,2,Artist,Title of the song (feat. Name),Album,1,1000,200000\n" "PIC,A1B2C3,0,1000,4000,Title\n" "COV,A1B2C3,Title\n"
        "LOG,Cover: klein 460 B nach 300 ms%2C gross HTTP 200%2C 4026 B%2C geladen in 400 ms%2C gesendet in 900 ms%2C Speicher 50000/38912\n"
        "LYR,1,1,12340,15670,The small grey car waits at the old bridge,EAADAPCAdFAsEA2DBA\n"
        "LYR,1,2,16010,19230,We drive north along the river until it stops raining,CAAGAOGAdDAqFA4EBH\n"
        "LYR,1,3,20120,23450,Heute fahren wir erst zum Markt und dann zum See,EAAFAPGAdFAsFA3EBG\n"
        "LYR,1,4,24560,27890,Turn left at the bakery%2C then follow the signs,HAAEAPFAcCAqFA5EBF\n";
    const char *p;
    int k;
    memset(l, 0, sizeof *l);
    for (k = 0; k < 1 << LP_BITS; k++) l->tab[k] = 2048 << 4;
    for (k = 0; k < 6; k++) l->w[k] = 20000;
    for (p = prime; *p; p++) lp_letter(l, NULL, (unsigned char)*p);
}

/* text without line end -> out (room for LP_MAX): bytes, 0 = does not fit (then lp_start() on both sides) */
CP_FN int lp_pack(lp_t *l, const char *text, unsigned char *out)
{
    cp_code_t c;
    unsigned char check = 0;
    int n;
    cp_open(&c, out, LP_MAX - 1, 1);
    for (; *text; text++) { check ^= (unsigned char)*text; lp_letter(l, &c, (unsigned char)*text); }
    lp_letter(l, &c, '\n');
    n = cp_close(&c);
    if (n) out[n++] = check;
    return n;
}

/* the text (size: with its 0): length, -1 = something is wrong */
CP_FN int lp_unpack(lp_t *l, const unsigned char *in, int n, char *text, int size)
{
    cp_code_t c;
    unsigned char check = 0;
    int k = 0, ch;
    if (n < 2) return -1;
    cp_open(&c, (unsigned char *)in, n - 1, 0);
    while ((ch = lp_letter(l, &c, 0)) != '\n') {
        if (k >= size - 1 || !ch) return -1;
        text[k++] = (char)ch; check ^= (unsigned char)ch;
    }
    text[k] = 0;
    return check == in[n - 1] ? k : -1;
}
#endif
