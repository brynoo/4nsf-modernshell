/* espnet - one TCP connection to the ESP32 (Windows CE). A thread of its own connects, sends and
 * receives; the window thread only moves bytes in and out of two buffers, so nothing on the
 * screen waits for the radio. Over Bluetooth PAN (docs/architecture.md) the lines are esplink's. */
#ifndef ESPNET_H
#define ESPNET_H

#define ESPNET_HOST "192.168.100.1"      /* the ESP32 on the PAN link */
#define ESPNET_PORT 8097

/* prepare: called on the thread before every connect, 0 = not yet (no address); may be NULL */
int  espnet_start(const char *ip, int tcp_port, int (*prepare)(void));
void espnet_allow(int up);
void espnet_restart(void);               /* ends the connection now; the thread connects again */               /* 1 = the Bluetooth link is up: connect, and again after a break */
int  espnet_connected(void);
int  espnet_failures(int reset);              /* connects failed in a row since the last good one or espnet_allow() */
const char *espnet_host(void);           /* address of the ESP32, "" = not started */
unsigned espnet_generation(void);        /* counts the connections made: a new one needs the greeting again */
int  espnet_send(const char *data, int length);      /* 1 = taken */
int  espnet_read(char *out, int size);               /* bytes received so far */

#endif
