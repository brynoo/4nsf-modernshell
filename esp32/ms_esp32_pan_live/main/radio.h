/* radio - passes a web radio station on to the Garmin (TCP 8098). The Garmin sends "RADIO <number>\n" and gets
 * "MSRADIO OK <metaint>\n" and then the station's bytes as they come (MP3 with ICY titles), or "MSRADIO ERR <text>\n".
 * Plain sockets, so shell/test/webradio_test.c runs this very file on the Mac. */
#ifndef RADIO_H
#define RADIO_H
#include <stdbool.h>

void radio_task(void *arg);                  /* never returns */

/* provided by net.c (or the test) */
bool radio_internet(void);                   /* the hotspot is up */
bool radio_peer_ok(unsigned addr);           /* IPv4, host order: may this one listen? */
void radio_log(const char *text, int value);
void radio_rate(int kbs, int wait_internet_ms, int wait_garmin_ms);   /* every 20 s while it plays */
long long radio_us(void);                    /* time in microseconds */
void radio_flicker(void);                    /* data on the line: LED */
#endif
