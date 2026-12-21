/* cover - makes an album cover small before it goes over Bluetooth: JPEG in, square picture of `side` pixels (a multiple of
 * 4, at most 256) out, packed as coverpack.h says.
 * Plain C; the decoder comes from outside (ESP32: the one in the ROM, Mac test: stb_image). */
#ifndef COVER_H
#define COVER_H

/* gives the next n bytes of the JPEG (less at the end). The picture is decoded while it is loading: keeping all of it took
 * 36 KB and left 7 KB free (measured 2026-12-19) */
typedef int (*cover_read_t)(unsigned char *buf, int n);

/* n RGB pixels of line y from column x on; w, h: size of the whole picture; 0 stops. The decoder delivers block after block:
 * in every line from left to right, and up to 16 lines (a full 16, counted from the top) side by side */
typedef int (*cover_piece_t)(void *arg, int x, int y, int n, int w, int h, const unsigned char *rgb);

/* decodes and calls piece() for all of the picture. 1 = everything delivered */
int cover_decode(cover_read_t read, cover_piece_t piece, void *arg);

/* returns the bytes written to out, 0 = not possible (format, memory, smaller than side, does not fit into max) */
int cover_shrink(cover_read_t read, int side, int quality, unsigned char *out, int max);

#endif
