/* media - music files: tags, cover art, MP3 decoding. Platform-independent (stdio only).
 * The decoder is Helix MP3 (fixed point: fast on the unit's ARM without floating-point unit). */
#ifndef MEDIA_H
#define MEDIA_H

#include <stdint.h>
#include <stdio.h>

typedef struct {
    char title[96], artist[96], album[96];
    int track;
    long cover_offset, cover_length;   /* embedded picture (ID3 APIC/PIC) in the file, 0 = none */
    long audio_offset;                 /* first byte after the ID3v2 tag */
} media_tags_t;

/* Reads ID3v2.2/2.3/2.4 (and ID3v1 as fallback). Empty strings if nothing found. Returns 0 on success. */
int media_read_tags(const char *path, media_tags_t *out);

/* Decodes a cover (JPEG/PNG bytes) and scales it to size x size (centre crop) into out (0xRRGGBB).
 * Returns 0 on success. */
int media_cover_scale(const unsigned char *bytes, int length, int size, uint32_t *out);

/* Reads the embedded cover of a file, scaled; 0 on success. */
int media_cover_from_file(const char *path, const media_tags_t *tags, int size, uint32_t *out);

/* ---- decoding ---- */
typedef struct media_decoder media_decoder_t;

/* bytes for a stream: up to size into out, returns how many there are now (0 = none yet) */
typedef int (*media_read_fn)(void *ctx, unsigned char *out, int size);
media_decoder_t *media_open_stream(media_read_fn read, void *ctx);   /* media_decode() = 0: no data now, ask again */
media_decoder_t *media_open(const char *path);
/* Fills up to max_samples interleaved 16-bit samples; returns count (0 = end, <0 = error). */
int  media_decode(media_decoder_t *d, int16_t *pcm, int max_samples);
int  media_rate(const media_decoder_t *d);       /* Hz, known after the first decode */
int  media_channels(const media_decoder_t *d);
int  media_position_ms(const media_decoder_t *d);
int  media_duration_ms(const media_decoder_t *d); /* estimate from bitrate and file size */
int  media_seek_ms(media_decoder_t *d, int ms);   /* approximate (byte position), 0 on success */
void media_close(media_decoder_t *d);

#endif
