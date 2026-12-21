/* net - WLAN, HTTPS, the TCP server on the PAN link and the settings */
#ifndef NET_H
#define NET_H
#include <stdbool.h>
void net_start(void);                    /* after NVS, esp_netif and Bluetooth are up */
bool net_garmin_up(void);                /* a Garmin talks to the server */
bool net_link_sleep(void);               /* setting sleep=: the Bluetooth link may sleep between two pieces of data */
void net_led(bool bluetooth_up);         /* called every 100 ms or faster */
const char *net_park(void);              /* "lat lon hh:mm" of the last parking place, "" = none */
#endif
