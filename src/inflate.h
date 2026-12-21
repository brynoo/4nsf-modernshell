/* inflate - raw DEFLATE decoder for the packed map pages (map.c). No zlib on the unit. */
#ifndef INFLATE_H
#define INFLATE_H

#include <stdint.h>

/* decodes one complete raw-deflate stream; returns the bytes written, or -1 on bad data */
int inflate_raw(const uint8_t *in, unsigned in_len, uint8_t *out, unsigned out_len);

#endif
