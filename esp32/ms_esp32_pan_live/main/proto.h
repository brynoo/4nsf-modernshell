/* proto - what the ESP32 says to ModernShell (docs/architecture.md), plain C: no ESP-IDF in here, so
 * shell/test/panproto_test.c runs it on the Mac against the Garmin side (src/esplink.c).
 *
 * Two tasks use it: the link task feeds lines (proto_line) and answers at once; everything that
 * needs the internet becomes a job for the service task (proto_job), so $PING is always answered. */
#ifndef PROTO_H
#define PROTO_H

typedef enum { JOB_NONE, JOB_FIND, JOB_FUEL, JOB_WEATHER, JOB_TRAFFIC, JOB_BLITZER, JOB_MUSIC, JOB_LYRICS, JOB_NEXT } job_kind_t;
typedef struct { job_kind_t kind; int id; char text[96]; } job_t;

/* provided by net.c (or the test) */
void proto_send(const char *line, int length);               /* one finished line to the Garmin */
void proto_lock(int on);                                     /* one task at a time (the same one may take it twice) */
int  proto_http(const char *url, char *body, int size);      /* GET; status, < 0 = no connection */
int  proto_http_auth(const char *url, const char *auth, const char *form, char *body, int size);
                                                             /* with "Authorization:"; form != NULL: POST */
int  proto_stream(const char *url, const char *auth, int (*part)(void *arg, const char *data, int n, int size), void *arg, int limit);
                                                             /* GET (auth: "Authorization:" or NULL), the answer in pieces (size: of all, < 0 = not known); part() = 0 stops */
int  proto_pull(const char *url, void (*use)(void *arg), void *arg);   /* GET; with status 200 use() fetches the answer itself: */
int  proto_read(unsigned char *buf, int n);                   /* next n bytes, less = the end or cut off */
int  proto_queue(const job_t *job);                          /* 1 = taken */
void proto_state(int *wlan, int *internet);
int  proto_rssi(void);                                       /* WLAN signal in dBm, 0 = not connected */
void proto_restart(void);                                    /* the Garmin asked: restart the ESP32 */
const char *proto_reset_reason(void);                        /* why the ESP32 started last: one word, no comma */
const char *proto_ip(void);                                  /* address on the hotspot, "" = none */
void proto_park_store(double lat, double lon, const char *hhmm);   /* the Garmin: the car was parked here */
void proto_memory(int *left, int *block);                     /* free bytes, and the largest free block */
unsigned proto_ms(void);                                     /* milliseconds since the start */
const char *proto_last_drop(void);                           /* why the last connection to the Garmin ended, "" = none */
long proto_time(void);                                       /* unix time, 0 = not known */
const char *proto_tk(void);                                  /* Tankerkoenig key, "" = none */
const char *proto_tt(void);                                  /* TomTom key, "" = none */
int  proto_blitzer(void);                                    /* 1 = blitzer.de is switched on */
int  proto_quota(void);                                      /* counts a TomTom request; 0 = the free ones are used up */
const char *proto_spotify(int which);                        /* 0 client id, 1 secret, 2 refresh token; "" = none */
void proto_spotify_token(const char *refresh);               /* Spotify gave a new refresh token: keep it */
void proto_log(const char *text);                            /* a line for the serial monitor */

#define PROTO_BODY 12288                                     /* largest JSON answer read */

void proto_connected(void);                                  /* a Garmin connected: start fresh */
void proto_line(char *line);                                 /* "$...*CS" without the line end */
void proto_tick(unsigned now_ms);                            /* a few times a second, link up */
void proto_traffic_key(void);                                /* a new key was entered */
void proto_traffic_info(int *status, int *bytes, int *found, int *blz_status, int *blz_found);  /* last TomTom request, for the monitor */
void proto_job(const job_t *job, char *body, int size);      /* service task; body: work space */
int  proto_key(const char *name, const char *arg);          /* a button of the iPhone page */
/* what the Garmin reported for the page: fav 0.., "" = no more; info 0 destination, 1 arrival, 2 km, 3 playing, 4 title, 5 voice */
const char *proto_fav(int k);
const char *proto_info(int k);
void proto_goto(double lat, double lon, const char *text);   /* the iPhone page: navigate there (lat = lon = 0: look up text) */

#endif
