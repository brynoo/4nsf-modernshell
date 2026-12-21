/* media_test <file.mp3> <out.raw> <cover.png>: prints tags, decodes to raw s16le, writes the scaled cover */
#include "../src/media.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb_image_write.h"

int main(int argc, char **argv)
{
    media_tags_t t;
    media_decoder_t *d;
    static int16_t pcm[8192];
    static uint32_t cover[168 * 168];
    static unsigned char rgb[168 * 168 * 3];
    long total = 0;
    int n, k;
    clock_t c0;
    FILE *out;

    if (argc != 4) return 2;
    media_read_tags(argv[1], &t);
    printf("title  '%s'\nartist '%s'\nalbum  '%s'\ntrack  %d\ncover  %ld bytes at %ld, audio at %ld\n",
           t.title, t.artist, t.album, t.track, t.cover_length, t.cover_offset, t.audio_offset);
    if (!media_cover_from_file(argv[1], &t, 168, cover)) {
        for (k = 0; k < 168 * 168; k++) {
            rgb[3 * k] = cover[k] >> 16; rgb[3 * k + 1] = cover[k] >> 8; rgb[3 * k + 2] = cover[k];
        }
        stbi_write_png(argv[3], 168, 168, 3, rgb, 168 * 3);
        printf("cover  scaled to 168x168 -> %s\n", argv[3]);
    } else
        printf("cover  none\n");

    if (!(d = media_open(argv[1])) || !(out = fopen(argv[2], "wb"))) { printf("open failed\n"); return 1; }
    c0 = clock();
    while ((n = media_decode(d, pcm, 8192)) > 0) {
        fwrite(pcm, 2, n, out);
        total += n;
    }
    printf("audio  %d Hz, %d ch, %ld samples, decoded %d ms, estimated duration %d ms, cpu %.0f ms\n",
           media_rate(d), media_channels(d), total, media_position_ms(d), media_duration_ms(d),
           (double)(clock() - c0) * 1000 / CLOCKS_PER_SEC);
    fclose(out);
    media_close(d);
    return n < 0;
}
