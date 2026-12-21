/* webradio_test - the ESP32's relay (radio.c) and the Garmin's side (webradio.c, media.c) together on the Mac.
 *   webradio_test            title parsing and ring buffer, no network
 *   webradio_test live [s]   every station for s seconds over the real internet */
#include <arpa/inet.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "../src/media.h"
#include "../src/webradio.h"
#include "../esp32/ms_esp32_pan_live/main/radio.h"

void plat_log(const char *f, ...) { va_list a; va_start(a, f); printf("  log "); vprintf(f, a); printf("\n"); va_end(a); }
FILE *plat_fopen(const char *p) { return fopen(p, "rb"); }
void wrp_wake(void) {}
bool radio_internet(void) { return true; }
bool radio_peer_ok(unsigned a) { return a == 0x7F000001; }
void radio_log(const char *t, int v) { printf("  esp %s %d\n", t, v); }
void radio_flicker(void) {}
void radio_rate(int k, int a, int b) { printf("  esp rate %d KB/s, waited internet %d ms, garmin %d ms\n", k, a, b); }
#include <sys/time.h>
long long radio_us(void) { struct timeval t; gettimeofday(&t, NULL); return t.tv_sec * 1000000LL + t.tv_usec; }

static int fail;
#define CHECK(c) do { if (!(c)) { printf("webradio: FAILED line %d: %s\n", __LINE__, #c); fail++; } } while (0)
static double now(void) { struct timeval t; gettimeofday(&t, NULL); return t.tv_sec + t.tv_usec / 1e6; }

static void offline(void)
{
    /* 10 bytes of sound, title block, again: cut into pieces of every size */
    char s[2000], title[64] = "StreamTitle='M\xC3\xB6" "we - Nie Genug';StreamUrl='';";
    int n = sprintf(s, "MSRADIO OK 10\n"), cut, k, blocks;
    for (blocks = 0; blocks < 5; blocks++) {
        memcpy(s + n, "0123456789", 10); n += 10;
        if (blocks == 1) { s[n++] = 4; memcpy(s + n, title, 64); n += 64; } else s[n++] = 0;
    }
    for (cut = 1; cut < 100; cut++) {
        unsigned char out[100];
        wr_link_begin(); wr.title[0] = wr.artist[0] = 0;
        for (k = 0; k < n; k += cut) CHECK(wr_feed(s + k, n - k < cut ? n - k : cut));
        CHECK(wr_stored() == 50 && wr_take(NULL, out, 100) == 50 && !memcmp(out, "01234567890123456789", 20));
        CHECK(!strcmp(wr.artist, "M\xC3\xB6we") && !strcmp(wr.title, "Nie Genug"));
    }
    wr_link_begin(); CHECK(!wr_feed("MSRADIO ERR Kein Internet\n", 26) && !strcmp(wr.error, "Kein Internet"));
    wr_link_begin(); CHECK(!wr_feed("MSPAN-OK\n", 9));
    wr_link_begin(); CHECK(wr_feed("MSRADIO OK 0\n", 13));            /* around the end of the ring many times */
    {
        static char in[5000]; static unsigned char out[5000];
        unsigned a = 1, b = 1; int round, bad = 0;
        for (round = 0; round < 2000; round++) {
            for (k = 0; k < 5000; k++) { a = a * 1103515245u + 12345; in[k] = (char)(a >> 16); }
            wr_feed(in, 5000);
            if (round < 100) continue;
            if (wr_take(NULL, out, 5000) != 5000) bad++;
            for (k = 0; k < 5000; k++) { b = b * 1103515245u + 12345; bad += out[k] != (unsigned char)(b >> 16); }
        }
        CHECK(!bad && wr_stored() == 500000);
    }
}

static void live(int ch, int seconds)
{
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(WR_PORT), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int fd = socket(AF_INET, SOCK_STREAM, 0), n;
    char b[4096];
    static int16_t pcm[8192];
    media_decoder_t *d = media_open_stream(wr_take, NULL);
    double t0 = now(), t_start = 0, samples = 0; long loud = 0;
    struct timeval tv = { .tv_sec = 10 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    CHECK(!connect(fd, (struct sockaddr *)&to, sizeof to));
    wr_link_begin(); wr.bytes = 0; wr.title[0] = wr.artist[0] = 0;
    sprintf(b, "RADIO %d\n", ch); send(fd, b, strlen(b), 0);
    while (now() - t0 < seconds) {
        n = recv(fd, b, sizeof b, 0);
        if (n <= 0 || !wr_feed(b, n)) { printf("  ended: %d %s\n", n, wr.error); fail++; break; }
        if (!t_start && wr.bytes >= WR_START) t_start = now() - t0;
        while ((n = media_decode(d, pcm, 8192)) > 0) { int k; samples += n; for (k = 0; k < n; k += 64) loud += abs(pcm[k]); }
    }
    printf("webradio: %s: %u KB in %d s, start after %.1f s, %d Hz %d ch, %.1f s of sound (mean level %ld), \"%s\" / \"%s\"\n", wr_channels[ch].name,
           wr.bytes / 1024, seconds, t_start, media_rate(d), media_channels(d), samples / 2 / 44100, samples ? loud * 64 / (long)samples : 0, wr.artist, wr.title);
    CHECK(samples / 2 / 44100 > seconds * 0.8 && loud > 0 && wr.title[0]);
    media_close(d); close(fd);
}

int main(int argc, char **argv)
{
    offline();
    if (argc > 1) {
        pthread_t t; int k;
        pthread_create(&t, NULL, (void *(*)(void *))radio_task, NULL); usleep(200000);
        for (k = 0; k < WR_CHANNELS; k++) live(k, argc > 2 ? atoi(argv[2]) : 12);
    }
    printf("webradio: %s\n", fail ? "FAILED" : "ok");
    return fail != 0;
}
