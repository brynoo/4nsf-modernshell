/* webradio - the stations of DJ Enrico Ostendorf (enricoostendorf.de) over the phone's internet.
 *
 *   station --HTTP--> ESP32 (radio.c) --Bluetooth, TCP 8098--> ring buffer --Helix--> waveOut
 *
 * The ESP32 passes the station's bytes on unchanged, after one line "MSRADIO OK <metaint>\n". The titles
 * (ICY metadata) are in the stream and are taken out here. This file is plain C (ring buffer, title, states);
 * webradio_ce.c has the threads and the sound. Tested by test/webradio_test.c. */
#ifndef WEBRADIO_H
#define WEBRADIO_H

#define WR_PORT     8098
#define WR_CHANNELS 3
#define WR_RING     (512 * 1024)         /* 21 s at 192 kbit/s */
#define WR_START    (96 * 1024)          /* 4 s in the buffer before the sound starts */

enum { WR_OFF, WR_CONNECTING, WR_BUFFERING, WR_PLAYING, WR_FAILED };

typedef struct { const char *name, *line; } wr_channel_t;
extern const wr_channel_t wr_channels[WR_CHANNELS];

typedef struct {
    volatile int wanted;                 /* the driver wants to hear it (also while it is still connecting) */
    volatile int channel;                /* 0 .. WR_CHANNELS-1, stays after a stop */
    volatile int state;                  /* WR_* */
    volatile int held;                   /* quiet during a call: wanted, but not connected */
    char artist[96], title[96];          /* from the station, "" = none */
    char error[64];
    volatile unsigned title_no;          /* counts title changes */
    volatile unsigned bytes;             /* received since the last start */
    volatile int rate;                   /* KB/s over the last 20 s, -1 = not measured yet */
    volatile int dry;                    /* ran dry since the start */
} webradio_t;
extern webradio_t wr;

/* driver (window thread) */
void webradio_play(int channel);
void webradio_stop(void);
void webradio_hold(int on);              /* a call: off and on again by itself */
int  webradio_percent(void);             /* how full the buffer is for the start, 0 .. 100 */
int  webradio_redraw(void);              /* 1 once after something visible changed */

/* between the two threads of webradio_ce.c (one writes, one reads: no lock needed) */
void wr_link_begin(void);                /* a new connection: waits for the MSRADIO line */
int  wr_feed(const char *data, int n);   /* received bytes; 0 = the ESP32 said no (wr.error) */
int  wr_room(void);                      /* bytes wr_feed() can take now */
int  wr_stored(void);
int  wr_take(void *ctx, unsigned char *out, int size);      /* for media_open_stream() */
void wr_flush(void);                     /* only while nobody feeds or takes */

/* provided by webradio_ce.c (or the preview) */
void wrp_wake(void);
#endif
