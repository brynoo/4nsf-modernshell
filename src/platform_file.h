/* platform_file - file access with UTF-8 paths.
 * Windows CE: fopen() takes ANSI names, so umlauts in file names would break; the CE layer
 * converts UTF-8 to UTF-16 and uses _wfopen. The Mac uses fopen directly. */
#ifndef PLATFORM_FILE_H
#define PLATFORM_FILE_H

#include <stdio.h>

FILE *plat_fopen(const char *utf8_path);            /* read, binary */

/* lists one directory: calls fn for every entry (not "." / ".."); returns 0 if it could be read */
typedef void (*plat_dir_fn)(void *ctx, const char *name, int is_dir);
int plat_list_dir(const char *utf8_dir, plat_dir_fn fn, void *ctx);

/* debug log (debug.txt next to the program on the unit; the previous start's as debug-vorher.txt):
 * one line per call, with the time since start. Thread-safe. */
void plat_log(const char *fmt, ...);
/* names what the UI thread is doing right now (performance log: a hang names its phase);
 * a string literal, kept as a pointer */
void plat_phase(const char *name);
/* runs fn(arg) on a worker thread (Mac preview: right away); 0 = started */
int plat_thread(void (*fn)(void *), void *arg);

#endif
