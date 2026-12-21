/* msline.h - ESP32 side of the esplink line format (docs/architecture.md), plain C.
 *
 *   $TYPE,field,field*CS\n      CS = XOR of the bytes between '$' and '*', two hex digits
 *
 * Used by the ESP32 firmware and, on the host, by test/espbt_test.c, which
 * checks it against the Garmin side (esplink.c): both must build identical lines. */
#ifndef MSLINE_H
#define MSLINE_H

#include <stdio.h>
#include <string.h>

#define MSLINE_MAX 240

/* "WX,21.5,1,Sonnig" -> "$WX,21.5,1,Sonnig*CS\n". The body is taken as it is (the caller
 * escapes , * $ % in texts as %2C %2A %24 %25). Returns the length, 0 if it does not fit. */
static int msline_build(char *out, int size, const char *body)
{
    unsigned cs = 0;
    int n = (int)strlen(body), k;
    if (n + 6 > size || n + 5 > MSLINE_MAX) return 0;
    out[0] = '$';
    for (k = 0; k < n; k++) { out[k + 1] = body[k]; cs ^= (unsigned char)body[k]; }
    return 1 + n + snprintf(out + 1 + n, size - 1 - n, "*%02X\n", cs & 0xFF);
}

/* checks a received line ("$...*CS", without \n); returns 1 and cuts it to "TYPE,..." in place */
static int msline_check(char *line)
{
    char *star = strrchr(line, '*');
    unsigned cs = 0, want;
    char *p;
    if (line[0] != '$' || !star || strlen(star) != 3) return 0;
    if (sscanf(star + 1, "%2X", &want) != 1) return 0;
    for (p = line + 1; p < star; p++) cs ^= (unsigned char)*p;
    if ((cs & 0xFF) != want) return 0;
    *star = 0;
    memmove(line, line + 1, strlen(line + 1) + 1);
    return 1;
}

/* collects bytes into lines; returns 1 when `line` holds a complete line (without \r\n) */
typedef struct { char buf[MSLINE_MAX + 8]; int len, skip; } msline_rx_t;

static int msline_rx(msline_rx_t *rx, char c, char *line, int size)
{
    if (c == '$') { rx->len = 0; rx->skip = 0; }
    if (c == '\n' || c == '\r') {
        int done = rx->len && !rx->skip && rx->len < size;
        if (done) { memcpy(line, rx->buf, rx->len); line[rx->len] = 0; }
        rx->len = 0; rx->skip = 0;
        return done;
    }
    if (rx->len >= MSLINE_MAX) { rx->skip = 1; return 0; }
    if (!rx->len && c != '$') return 0;
    rx->buf[rx->len++] = c;
    return 0;
}

#endif
