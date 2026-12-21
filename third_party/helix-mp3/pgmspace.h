/* shim: plain memory on the PC and on Windows CE (the ESP port keeps tables in flash) */
#ifndef PGMSPACE_SHIM_H
#define PGMSPACE_SHIM_H
#define PROGMEM
#define pgm_read_word(p) (*(p))
#define pgm_read_byte(p) (*(p))
#define pgm_read_dword(p) (*(p))
#endif
