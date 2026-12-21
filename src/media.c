/* media - see media.h */
#include "media.h"
#include "platform_file.h"
#include "../third_party/helix-mp3/mp3dec.h"

#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_THREAD_LOCALS
#define STBI_ASSERT(x)
#include "../third_party/stb_image.h"

/* ---------------------------------------------------------------- text helpers */

/* appends code point cp as UTF-8 */
static int put_utf8(char *dst, int at, int size, unsigned cp)
{
    char t[4];
    int n, k;
    if (cp < 0x80) { t[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { t[0] = (char)(0xC0 | cp >> 6); t[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else { t[0] = (char)(0xE0 | cp >> 12); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[2] = (char)(0x80 | (cp & 0x3F)); n = 3; }
    if (at + n >= size) return at;
    for (k = 0; k < n; k++) dst[at + k] = t[k];
    return at + n;
}

/* ID3 text frame body (encoding byte + text) -> UTF-8 */
static void id3_text(const unsigned char *p, long n, char *dst, int size)
{
    int enc, o = 0;
    long i;
    dst[0] = 0;
    if (n < 1) return;
    enc = p[0]; p++; n--;
    if (enc == 0) {                                     /* ISO-8859-1 */
        for (i = 0; i < n && p[i]; i++) o = put_utf8(dst, o, size, p[i]);
    } else if (enc == 3) {                              /* UTF-8 */
        for (i = 0; i < n && p[i] && o < size - 1; i++) dst[o++] = (char)p[i];
    } else {                                            /* UTF-16 with BOM (1) or big endian (2) */
        int be = enc == 2;
        if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) { be = 0; p += 2; n -= 2; }
        else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { be = 1; p += 2; n -= 2; }
        for (i = 0; i + 1 < n; i += 2) {
            unsigned c = be ? (unsigned)(p[i] << 8 | p[i + 1]) : (unsigned)(p[i + 1] << 8 | p[i]);
            if (!c) break;
            if (c >= 0xD800 && c < 0xE000) c = '?';     /* no emoji etc. in the font anyway */
            o = put_utf8(dst, o, size, c);
        }
    }
    dst[o] = 0;
    while (o > 0 && dst[o - 1] == ' ') dst[--o] = 0;
}

static long syncsafe(const unsigned char *b) { return (long)b[0] << 21 | (long)b[1] << 14 | (long)b[2] << 7 | b[3]; }
static long be32(const unsigned char *b) { return (long)b[0] << 24 | (long)b[1] << 16 | (long)b[2] << 8 | b[3]; }

/* ---------------------------------------------------------------- tags */

int media_read_tags(const char *path, media_tags_t *t)
{
    FILE *f = plat_fopen(path);
    unsigned char h[10];
    memset(t, 0, sizeof *t);
    if (!f) return -1;

    if (fread(h, 1, 10, f) == 10 && !memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        int ver = h[3];
        long size = syncsafe(h + 6), pos = 10, end;
        unsigned char *tag;
        t->audio_offset = 10 + size + ((h[5] & 0x10) ? 10 : 0);
        if (size > 0 && size < 16 * 1024 * 1024 && (tag = (unsigned char *)malloc(size))) {
            if ((long)fread(tag, 1, size, f) == size) {
                end = size;
                pos = 0;
                if (ver >= 3 && (h[5] & 0x40) && size >= 4)            /* extended header */
                    pos = ver == 4 ? syncsafe(tag) : be32(tag) + 4;
                while (pos + (ver == 2 ? 6 : 10) <= end) {
                    char id[5] = { 0 };
                    long n;
                    const unsigned char *body;
                    if (ver == 2) {
                        memcpy(id, tag + pos, 3);
                        n = (long)tag[pos + 3] << 16 | tag[pos + 4] << 8 | tag[pos + 5];
                        body = tag + pos + 6;
                    } else {
                        memcpy(id, tag + pos, 4);
                        n = ver == 4 ? syncsafe(tag + pos + 4) : be32(tag + pos + 4);
                        body = tag + pos + 10;
                    }
                    if (!id[0] || n <= 0 || body + n > tag + end) break;
                    if (!strcmp(id, "TIT2") || !strcmp(id, "TT2")) id3_text(body, n, t->title, sizeof t->title);
                    else if (!strcmp(id, "TPE1") || !strcmp(id, "TP1")) id3_text(body, n, t->artist, sizeof t->artist);
                    else if (!strcmp(id, "TALB") || !strcmp(id, "TAL")) id3_text(body, n, t->album, sizeof t->album);
                    else if (!strcmp(id, "TRCK") || !strcmp(id, "TRK")) {
                        char tr[16]; id3_text(body, n, tr, sizeof tr); t->track = atoi(tr);
                    } else if ((!strcmp(id, "APIC") || !strcmp(id, "PIC")) && !t->cover_length) {
                        /* enc, mime (or 3-byte format), picture type, description, data */
                        const unsigned char *q = body + 1, *e = body + n;
                        int enc = body[0];
                        if (ver == 2) q += 3; else { while (q < e && *q) q++; q++; }
                        q++;                                           /* picture type */
                        if (enc == 1 || enc == 2) { while (q + 1 < e && (q[0] || q[1])) q += 2; q += 2; }
                        else { while (q < e && *q) q++; q++; }
                        if (q < e) {
                            t->cover_offset = 10 + (long)(q - tag);
                            t->cover_length = (long)(e - q);
                        }
                    }
                    pos = (long)(body - tag) + n;
                }
            }
            free(tag);
        }
    }

    if (!t->title[0] || !t->artist[0]) {                               /* ID3v1 at the end */
        unsigned char v1[128];
        if (!fseek(f, -128, SEEK_END) && fread(v1, 1, 128, f) == 128 && !memcmp(v1, "TAG", 3)) {
            char buf[32];
            int k, o;
            const struct { int at; char *dst; int size; } fields[3] = {
                { 3, t->title, sizeof t->title }, { 33, t->artist, sizeof t->artist }, { 63, t->album, sizeof t->album } };
            for (k = 0; k < 3; k++) {
                if (fields[k].dst[0]) continue;
                memcpy(buf, v1 + fields[k].at, 30); buf[30] = 0;
                o = 0;
                { int i; for (i = 0; i < 30 && buf[i]; i++) o = put_utf8(fields[k].dst, o, fields[k].size, (unsigned char)buf[i]); }
                fields[k].dst[o] = 0;
                while (o > 0 && fields[k].dst[o - 1] == ' ') fields[k].dst[--o] = 0;
            }
            if (!t->track && v1[125] == 0 && v1[126]) t->track = v1[126];
        }
    }
    fclose(f);
    return 0;
}

/* ---------------------------------------------------------------- cover */

int media_cover_scale(const unsigned char *bytes, int length, int size, uint32_t *out)
{
    int w, h, comp, side, x0, y0, x, y;
    unsigned char *img = stbi_load_from_memory(bytes, length, &w, &h, &comp, 3);
    if (!img) return -1;
    side = w < h ? w : h;                               /* centre crop to a square */
    x0 = (w - side) / 2; y0 = (h - side) / 2;
    for (y = 0; y < size; y++) {
        int sy0 = y0 + y * side / size, sy1 = y0 + (y + 1) * side / size;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (x = 0; x < size; x++) {                    /* box filter: integer average */
            int sx0 = x0 + x * side / size, sx1 = x0 + (x + 1) * side / size, sx, sy;
            unsigned r = 0, g = 0, b = 0, n = 0;
            if (side < size) {                          /* enlarging (the quick small cover): soft instead of blocks */
                int fx = (2 * x + 1) * side * 128 / size - 128, fy = (2 * y + 1) * side * 128 / size - 128, ix, iy, c, v[3];
                const unsigned char *p, *q;
                if (fx < 0) fx = 0;
                if (fy < 0) fy = 0;
                ix = fx >> 8; iy = fy >> 8; fx &= 255; fy &= 255;
                p = img + 3 * ((y0 + iy) * w + x0 + ix);
                q = iy + 1 < side ? p + 3 * w : p;
                for (c = 0; c < 3; c++) {
                    int right = ix + 1 < side ? 3 : 0;
                    v[c] = ((p[c] * (256 - fx) + p[c + right] * fx) * (256 - fy) + (q[c] * (256 - fx) + q[c + right] * fx) * fy) >> 16;
                }
                out[y * size + x] = (uint32_t)(v[0] << 16 | v[1] << 8 | v[2]);
                continue;
            }
            if (sx1 <= sx0) sx1 = sx0 + 1;
            for (sy = sy0; sy < sy1; sy++)
                for (sx = sx0; sx < sx1; sx++) {
                    const unsigned char *p = img + 3 * (sy * w + sx);
                    r += p[0]; g += p[1]; b += p[2]; n++;
                }
            out[y * size + x] = (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    }
    stbi_image_free(img);
    return 0;
}

int media_cover_from_file(const char *path, const media_tags_t *t, int size, uint32_t *out)
{
    FILE *f;
    unsigned char *buf;
    int ok = -1;
    if (!t->cover_length || t->cover_length > 4 * 1024 * 1024) return -1;
    if (!(f = plat_fopen(path))) return -1;
    buf = (unsigned char *)malloc(t->cover_length);
    if (buf && !fseek(f, t->cover_offset, SEEK_SET) && (long)fread(buf, 1, t->cover_length, f) == t->cover_length)
        ok = media_cover_scale(buf, (int)t->cover_length, size, out);
    free(buf);
    fclose(f);
    return ok;
}

/* ---------------------------------------------------------------- decoder */

#define IN_SIZE (16 * 1024)

struct media_decoder {
    FILE *f;                                            /* NULL: a stream (below) */
    media_read_fn read; void *read_ctx;
    HMP3Decoder mp3;
    unsigned char in[IN_SIZE];
    unsigned char *read_ptr;
    int bytes_left, eof;
    long audio_start, file_size;
    int rate, channels, bitrate;
    int xing_ms;                                        /* exact duration from a Xing/Info header, 0 = none */
    int16_t pcm[1152 * 2];                              /* one frame */
    int pcm_count, pcm_used;
    long samples_done;                                  /* per channel */
};

static void refill(media_decoder_t *d)
{
    size_t got;
    if (d->bytes_left > 0 && d->read_ptr != d->in)
        memmove(d->in, d->read_ptr, d->bytes_left);
    d->read_ptr = d->in;
    if (d->eof) return;
    if (d->read) { d->bytes_left += d->read(d->read_ctx, d->in + d->bytes_left, IN_SIZE - d->bytes_left); return; }
    got = fread(d->in + d->bytes_left, 1, IN_SIZE - d->bytes_left, d->f);
    if (got == 0) d->eof = 1;
    d->bytes_left += (int)got;
}

media_decoder_t *media_open(const char *path)
{
    media_tags_t tags;
    media_decoder_t *d = (media_decoder_t *)calloc(1, sizeof *d);
    if (!d) return NULL;
    media_read_tags(path, &tags);
    d->f = plat_fopen(path);
    d->mp3 = MP3InitDecoder();
    if (!d->f || !d->mp3) { media_close(d); return NULL; }
    fseek(d->f, 0, SEEK_END);
    d->file_size = ftell(d->f);
    d->audio_start = tags.audio_offset;
    fseek(d->f, d->audio_start, SEEK_SET);
    {   /* VBR files: the first frame may carry "Xing"/"Info" with the frame count */
        unsigned char b[2048];
        int n = (int)fread(b, 1, sizeof b, d->f), i;
        for (i = 0; i + 4 < n; i++)
            if (b[i] == 0xFF && (b[i + 1] & 0xE0) == 0xE0) break;
        if (i + 4 < n) {
            static const int rates[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };
            int ver = (b[i + 1] >> 3) & 3, sr = (b[i + 2] >> 2) & 3, mono = (b[i + 3] >> 6) == 3;
            int v = ver == 3 ? 0 : ver == 2 ? 1 : 2;     /* MPEG1, MPEG2, MPEG2.5 */
            int side = v == 0 ? (mono ? 17 : 32) : (mono ? 9 : 17);
            int at = i + 4 + side;
            if (sr < 3 && at + 12 < n && (!memcmp(b + at, "Xing", 4) || !memcmp(b + at, "Info", 4)) && (b[at + 7] & 1)) {
                long frames = (long)b[at + 8] << 24 | (long)b[at + 9] << 16 | b[at + 10] << 8 | b[at + 11];
                int spf = v == 0 ? 1152 : 576;
                d->xing_ms = (int)((double)frames * spf * 1000.0 / rates[v][sr]);
            }
        }
        fseek(d->f, d->audio_start, SEEK_SET);
    }
    d->read_ptr = d->in;
    return d;
}

media_decoder_t *media_open_stream(media_read_fn read, void *ctx)
{
    media_decoder_t *d = (media_decoder_t *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->read = read; d->read_ctx = ctx;
    if (!(d->mp3 = MP3InitDecoder())) { media_close(d); return NULL; }
    d->read_ptr = d->in;
    return d;
}

/* decodes the next frame into d->pcm; 0 at the end (a stream: no data at the moment) */
static int next_frame(media_decoder_t *d)
{
    int errors = 0;
    for (;;) {
        int offset, err;
        if (d->bytes_left < 2 * MAINBUF_SIZE) refill(d);
        if (d->read && d->bytes_left < MAINBUF_SIZE) return 0;
        if (d->bytes_left <= 0) return 0;
        offset = MP3FindSyncWord(d->read_ptr, d->bytes_left);
        if (offset < 0) {                               /* no sync in buffer: keep the last 3 bytes */
            if (d->eof) return 0;
            d->read_ptr += d->bytes_left - 3; d->bytes_left = 3;
            continue;
        }
        d->read_ptr += offset; d->bytes_left -= offset;
        if (d->bytes_left < MAINBUF_SIZE && !d->eof) { refill(d); continue; }
        err = MP3Decode(d->mp3, &d->read_ptr, &d->bytes_left, d->pcm, 0);
        if (err == ERR_MP3_NONE) {
            MP3FrameInfo info;
            MP3GetLastFrameInfo(d->mp3, &info);
            d->rate = info.samprate; d->channels = info.nChans;
            if (info.bitrate) d->bitrate = info.bitrate;
            d->pcm_count = info.outputSamps; d->pcm_used = 0;
            return 1;
        }
        if (err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
            if (d->eof && err == ERR_MP3_INDATA_UNDERFLOW) return 0;
            if (err == ERR_MP3_INDATA_UNDERFLOW) refill(d);
            continue;                                   /* bit reservoir fills up at the start */
        }
        /* broken frame: skip one byte and resync */
        if (++errors > 1000) return -1;
        if (d->bytes_left > 0) { d->read_ptr++; d->bytes_left--; }
    }
}

int media_decode(media_decoder_t *d, int16_t *pcm, int max_samples)
{
    int n = 0;
    while (n < max_samples) {
        int take;
        if (d->pcm_used >= d->pcm_count) {
            int r = next_frame(d);
            if (r < 0) return n ? n : -1;
            if (r == 0) break;
        }
        take = d->pcm_count - d->pcm_used;
        if (take > max_samples - n) take = max_samples - n;
        memcpy(pcm + n, d->pcm + d->pcm_used, take * sizeof(int16_t));
        d->pcm_used += take; n += take;
        if (d->channels) d->samples_done += take / d->channels;
    }
    return n;
}

int media_rate(const media_decoder_t *d) { return d->rate; }
int media_channels(const media_decoder_t *d) { return d->channels; }

int media_position_ms(const media_decoder_t *d)
{
    return d->rate ? (int)(d->samples_done * 1000 / d->rate) : 0;
}

int media_duration_ms(const media_decoder_t *d)
{
    long bytes = d->file_size - d->audio_start;
    if (d->xing_ms) return d->xing_ms;
    return d->bitrate ? (int)((double)bytes * 8000.0 / d->bitrate) : 0;   /* once per file, not per sample */
}

int media_seek_ms(media_decoder_t *d, int ms)
{
    long bytes;
    if (!d->bitrate || !d->rate || !d->f) return -1;
    bytes = (long)((double)ms * d->bitrate / 8000.0);
    if (bytes > d->file_size - d->audio_start) return -1;
    fseek(d->f, d->audio_start + bytes, SEEK_SET);
    d->eof = 0; d->bytes_left = 0; d->read_ptr = d->in;
    d->pcm_count = d->pcm_used = 0;
    d->samples_done = (long)ms * d->rate / 1000;
    return 0;
}

void media_close(media_decoder_t *d)
{
    if (!d) return;
    if (d->mp3) MP3FreeDecoder(d->mp3);
    if (d->f) fclose(d->f);
    free(d);
}
