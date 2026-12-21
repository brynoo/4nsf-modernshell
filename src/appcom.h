/* appcom - reads the unit's app-to-app messages (UDP on 127.0.0.1, 4nsf-devkit docs/apps/appcom.md).
 * Receive only: this app never sends AppCom messages. */
#ifndef APPCOM_H
#define APPCOM_H

#include <stdint.h>

/* Applies one received datagram to `ui`. Returns 1 if something the screens show changed.
 * msg_id receives the message id (or -1 if the datagram was not understood). */
/* first Int of the last payload (e.g. the shell's overlay state of message 31), or -1 */
extern int appcom_first_int;

int appcom_handle(const uint8_t *datagram, int length, int *msg_id);

#endif
