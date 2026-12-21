/* Checks the page inflater against zlib: real map pages and random data (all block types), and that
 * damaged input never writes outside the buffer. usage: inflate_test [map.msz] */
#include "../src/inflate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static uint8_t raw[32768], zip[70000], out[32768 + 16], ref[32768];
static unsigned deflate_to(const uint8_t *d, unsigned n, int level, int strategy)
{
    z_stream z; unsigned r;
    memset(&z, 0, sizeof z);
    deflateInit2(&z, level, Z_DEFLATED, -15, 9, strategy);
    z.next_in = (Bytef *)d; z.avail_in = n; z.next_out = zip; z.avail_out = sizeof zip;
    deflate(&z, Z_FINISH); r = (unsigned)z.total_out; deflateEnd(&z);
    return r;
}
int main(int argc, char **argv)
{
    int t, bad = 0, pages = 0;
    srand(5);
    for (t = 0; t < 600; t++) {
        unsigned n = (unsigned)(rand() % 32768) + 1, k, z;
        int kind = t % 5;
        for (k = 0; k < n; k++) raw[k] = (uint8_t)(kind == 0 ? rand() : kind == 1 ? rand() % 4 : kind == 2 ? k / 100 : kind == 3 ? (k % 12 < 3 ? rand() : k / 12) : 7);
        z = deflate_to(raw, n, t % 10, t % 7 == 0 ? Z_FIXED : t % 11 == 0 ? Z_HUFFMAN_ONLY : Z_DEFAULT_STRATEGY);
        memset(out, 0xEE, sizeof out);
        if (inflate_raw(zip, z, out, n) != (int)n || memcmp(out, raw, n) || out[n] != 0xEE) { printf("case %d differs\n", t); bad++; }
        for (k = 0; k < 20; k++) {                  /* damage: any answer, but stay inside */
            uint8_t keep = zip[k * z / 20];
            zip[k * z / 20] = (uint8_t)rand();
            out[n] = 0xEE; inflate_raw(zip, z, out, n);
            if (out[n] != 0xEE) { printf("case %d wrote outside\n", t); bad++; }
            zip[k * z / 20] = keep;
        }
        if (z > 4 && inflate_raw(zip, z / 2, out, n) == (int)n && memcmp(out, raw, n) == 0 && kind == 0) { printf("case %d: half the input accepted\n", t); bad++; }
    }
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        uint32_t h[8], *off, k, step;
        if (f && fread(h, 4, 8, f) == 8) {
            off = malloc(4 * (h[4] + 1)); if (fread(off, 4, h[4] + 1, f) != h[4] + 1) return 1;
            step = h[4] / 3000 + 1;
            for (k = 0; k + 1 < h[4]; k += step) {
                unsigned len = off[k + 1] - off[k];
                uLongf rl = sizeof ref; z_stream z;
                if (len == 32768) continue;
                fseek(f, off[k], SEEK_SET); if (fread(zip, 1, len, f) != len) return 1;
                memset(&z, 0, sizeof z); inflateInit2(&z, -15);
                z.next_in = zip; z.avail_in = len; z.next_out = ref; z.avail_out = (uInt)rl;
                inflate(&z, Z_FINISH); inflateEnd(&z);
                if (inflate_raw(zip, len, out, 32768) != 32768 || memcmp(out, ref, 32768)) { printf("page %u differs\n", k); bad++; }
                pages++;
            }
        }
    }
    printf("inflate: %s (600 cases, %d map pages)\n", bad ? "FAILED" : "ok", pages);
    return bad != 0;
}
