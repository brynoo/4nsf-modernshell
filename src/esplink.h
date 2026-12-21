/* esplink - the ESP32 "live data modem" on a serial line (docs/architecture.md).
 *
 * Text lines like NMEA:  $TYPE,field,field*CS\n  (CS = XOR of the bytes between $ and *).
 * Platform independent: bytes in with esp_rx(), lines out through esp_send() (platform hook).
 * Tested on the Mac by test/esplink_test.c. */
#ifndef ESPLINK_H
#define ESPLINK_H

#define ESP_LINE_MAX  240
#define ESP_HITS      10
#define ESP_TRAFFIC   16
#define ESP_PRICES    8
#define ESP_LYR_LINES 220            /* a song text: lines, bytes per line, words per line */
#define ESP_LYR_TEXT  192
#define ESP_LYR_WORDS 48
#define ESP_IMG_MAX   65536          /* largest cover in $IMG lines looked at; more than ESP_PIC_MAX is not kept */
#define ESP_IMG_CHUNK 132            /* bytes per $IMG line = 176 base64 characters */
#define ESP_PICS      24             /* covers kept (the newest used ones), bytes per cover, titles that belong to them */
#define ESP_PIC_MAX   12288          /* from 0.7 on; the ESP32 sends up to 11000 then */
#define ESP_NAMES     48

typedef struct { double lat, lon; char name[64], extra[64]; } esp_hit_t;
/* lat2/lon2: a point a little further along the road (direction of travel), = lat/lon when not sent */
typedef struct { double lat, lon, lat2, lon2; int kind, delay_min, length_m; char road[24], text[96]; } esp_traffic_t;
typedef struct {
    int ms, end_ms;                  /* start; end, -1 = not known */
    int words;                       /* 0 = only the line has a time */
    unsigned short at[ESP_LYR_WORDS];        /* first byte of each word ... */
    unsigned short ms20[ESP_LYR_WORDS];      /* ... and when it starts, 20 ms steps after the line */
    char text[ESP_LYR_TEXT];
} esp_lyric_t;
typedef struct { double lat, lon; int price_milli, open; char name[48]; } esp_price_t;
/* A cover: key = which picture it is (made from its address by the ESP32), version counts what came for it: first a small
 * soft one, then the sharp one. data: coverpack.h (starts with 'C') or a JPEG */
typedef struct { unsigned key; int size, version; unsigned used; unsigned char data[ESP_PIC_MAX]; } esp_pic_t;
typedef struct { unsigned key, no; char title[96]; } esp_name_t;       /* this song has that cover; no: higher = newer */

typedef struct {
    int seen;                        /* an $ESP line arrived since start */
    unsigned last_rx_ms;             /* now_ms of the last good line */
    int wlan, internet;
    int rssi;                        /* WLAN signal in dBm from the $ESP line (newer firmware), 0 = not sent */
    long up_s;                       /* seconds the ESP32 has been running (newer firmware), -1 = not sent */
    int links;                       /* connections made since the shell started */
    char reset_why[16];              /* why the ESP32 started last (newer firmware), "" = not sent */
    char ip[20];                     /* its address on the iPhone hotspot: the page for the iPhone, "" = none */
    int goto_new;                    /* the iPhone page sent a destination (esp_take_goto) */
    double goto_lat, goto_lon;       /* 0, 0: only a text, to be looked up in the map */
    char goto_text[96];
    char key[4][12], key_arg[4][48];  /* remote control on the iPhone page ($KEY), oldest first */
    int  key_count;
    char version[16];
    long time_unix;                  /* 0 = none yet */

    int find_id;                     /* id of the running / last search */
    int find_busy;                   /* waiting for hits */
    int hit_count;                   /* hits[0..hit_count) of the current search */
    esp_hit_t hits[ESP_HITS];

    int trf_count;                   /* current traffic list (replaced as a whole) */
    esp_traffic_t trf[ESP_TRAFFIC];
    int trf_new;                     /* list changed since esp_take_traffic_news() */

    int fuel_id, fuel_busy, price_count;
    esp_price_t prices[ESP_PRICES];

    int wx_valid, wx_temp_tenths, wx_code;
    char wx_text[32];

    /* now playing from the ESP32's music service (Spotify) and its cover (docs/architecture.md) */
    int now_valid, now_id, now_playing, now_pos_ms, now_len_ms;
    int now_no;                      /* counts the $NOW lines */
    char now_artist[96], now_title[96], now_album[96];
    int img_id;                      /* cover being received ($IMG id), 0 = none */
    int img_size, img_len, img_next; /* announced size, bytes so far, next line number */
    int img_ready_id;                /* last complete cover, 0 = none ($PIC: counts up) */
    char img_title[96];              /* the song it came with */
    int img_bad;                     /* covers dropped (gap, too big, bad base64) */
    int pic_no;                      /* counts everything that changes the covers */
    int pic_hits, pic_misses;        /* covers that were there already / had to be asked for again */

    /* the text of a song, asked for with esp_lyrics() */
    int lyr_id, lyr_busy, lyr_count; /* lyr_count grows while the lines come in */
    int lyr_kind;                    /* when done: 0 nothing found, 1 times per line, 2 per word, 3 no singing, -1 no answer */

    char error[64];                  /* last $ERR text, "" = none */
    char note[200];                  /* last $LOG text: diagnosis for debug.txt */
    int note_no;                     /* counts them */
    int bad_lines;                   /* checksum or format errors (diagnosis) */
} esp_t;

extern esp_t esp;
extern esp_lyric_t esp_lyr[ESP_LYR_LINES];
extern esp_pic_t esp_pics[ESP_PICS];
extern esp_name_t esp_names[ESP_NAMES];

void esp_init(void);
int  esp_rx(const char *bytes, int n, unsigned now_ms);   /* 1 = something on screen changed */
int  esp_line(const char *line, unsigned now_ms);         /* one line without \n, incl. $ and *CS */
void esp_tick(unsigned now_ms, int pos_valid, double lat, double lon, int kmh, int course);
int  esp_connected(unsigned now_ms);                      /* an answer within the last 45 s, and the link not reported down */
void esp_quiet(int on);                                   /* music runs over the same radio: say something every 15 s only, not every 5 */
void esp_link_down(void);                                 /* the connection ended: do not wait for the silence */
esp_pic_t *esp_pic(unsigned key);                         /* that cover, NULL = not here (any more) */
esp_pic_t *esp_pic_last(void);                            /* the one that came last */
int  esp_find(const char *text);                          /* starts a search, returns its id */
int  esp_fuel(const char *kind);                          /* "e5" / "e10" / "diesel" */
void esp_relink(void);                                    /* a new connection: say everything again */
void esp_restart_module(void);                            /* asks the ESP32 to restart ($RESET, newer firmware) */
void esp_send_park(double lat, double lon, int hour, int minute);   /* the car was parked here: for the iPhone page */
int  esp_take_key(char *name, char *arg, int arg_size);   /* name: 12 bytes; 0 = none */
int  esp_lyrics(const char *artist, const char *title, int seconds);   /* asks for the song text ($LYR), returns its id */
void esp_ask_music(void);                                 /* what does Spotify play now ($MUS), answered with $NOW */
/* for the iPhone page, sent on change only: favourites (names) and the route / the sound */
void esp_send_favs(const char *const *names, int n);
void esp_send_info(const char *dest, const char *arrival, int km, int playing, const char *title, int voice);
void esp_set_destination(int valid, double lat, double lon);
/* the way ahead as lat, lon pairs ($RTE), so that the ESP32 asks for traffic along it; fresh = a new route */
void esp_send_route(const double *latlon, int points, int fresh);
int  esp_take_traffic_news(void);                         /* 1 once after the list changed */
void esp_set_track(const char *artist, const char *title, const char *album);   /* sent as $TRACK on change */
const unsigned char *esp_cover(int *length);              /* bytes of cover esp.img_ready_id, NULL = none */

/* building blocks, also used by the tests and by the ESP32 side */
int  esp_build(char *out, int size, const char *type, const char *const *fields, int n);
int  esp_escape(char *out, int size, const char *text);
int  esp_unescape(char *text);                            /* in place, returns the length */
int  esp_base64_decode(const char *text, unsigned char *out, int size);   /* -1 = bad */
int  esp_base64_encode(const unsigned char *data, int n, char *out, int size);

/* platform hook: write one finished line (with \n) to the serial port */
void esp_send(const char *line, int length);

#endif
