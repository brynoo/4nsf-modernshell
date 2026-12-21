/* espbt - the ESP32 live-data modem over Bluetooth SPP instead of a cable (docs/architecture.md).
 *
 * Transport only: the lines are the same esplink lines ($TYPE,...*CS\n) as on a serial port.
 * The unit's nFore stack (BTCore.exe + nfBT.dll) does the Bluetooth part; this file holds the
 * decisions that do not need Windows CE, so they run in `make test`:
 *   - which paired device is the ESP32 (name starts with ESPBT_NAME),
 *   - when to ask the stack for an SPP connection (back-off, never during a call),
 *   - how a line is cut into pieces the stack accepts (BTCore truncates at 254 bytes),
 *   - whether a disconnect event belongs to the ESP32 (by address) or to the phone.
 * The Windows CE glue is in bt_ce.c (nfBT calls) and platform_ce.c (esp_port=bt). */
#ifndef ESPBT_H
#define ESPBT_H

#define ESPBT_NAME   "MS-ESP32"      /* Bluetooth name of the ESP32 sketch (shell/esp32/ms_esp32_spp) */
#define ESPBT_CHUNK  200             /* bytes per SppSend: nfBT takes < 256, BTCore wraps at 254 */

typedef struct {
    int connected;                   /* SPP link up (profile 4 state 3, or data seen) */
    int have_addr;                   /* addr below is the ESP32's */
    unsigned char addr[6];
    unsigned next_try_ms;            /* next connect attempt; 0 = as soon as possible */
    int tries;                       /* attempts since the last connection */
    unsigned last_try_ms, music_ms;  /* the last attempt; when music was last heard, 0 = never */
    int held;                        /* an attempt is due, but music plays */
    unsigned rx_bytes, tx_bytes, rx_chunks, tx_chunks, connects;
} espbt_t;

extern espbt_t espbt;

void espbt_init(unsigned now_ms);
int  espbt_name_matches(const char *name);                   /* 1 = this paired device is the ESP32 */
int  espbt_pick(int count, const char names[][48]);          /* index in the paired list, -1 = none */
int  espbt_should_try(unsigned now_ms, int call_active, int streaming);   /* 1 = ask for the link now (also plans the next try) */
void espbt_on_state(int up, const unsigned char *addr, unsigned now_ms);
int  espbt_is_esp_addr(const unsigned char *addr);           /* 1 = addr is the known ESP32 */
int  espbt_chunk(int length, int offset);                    /* size of the piece starting at offset, 0 = done */
unsigned espbt_delay_ms(int tries);                          /* pause after `tries` failed attempts */

#endif
