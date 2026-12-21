/* navidns - answers "navi.local" in the iPhone hotspot (multicast DNS, RFC 6762), so Safari finds the remote page
 * without its number. Only this one name and IPv4: Espressif's mdns component needs a download and more memory than
 * the ESP32 has left next to Bluetooth (11.8 KB at the lowest, log 2026-12-21).
 * Header only: net.c sends and receives, test/navidns_test.c checks the bytes on the Mac. */
#ifndef NAVIDNS_H
#define NAVIDNS_H

#include <stdint.h>
#include <string.h>

#define ND_PORT  5353
#define ND_GROUP 0xE00000FBu                                    /* 224.0.0.251 */
#define ND_MAX   80                                             /* the longest answer below */

#if defined(__GNUC__)
#define ND_FN static __attribute__((unused))
#else
#define ND_FN static
#endif

static const unsigned char nd_label[] = { 4, 'n', 'a', 'v', 'i', 5, 'l', 'o', 'c', 'a', 'l', 0 };

/* Is the name at q[at] "navi.local" (any case, maybe through pointers)? 1 yes, 0 no, -1 broken.
 * *next = the first byte after the name where it stands */
ND_FN int nd_name(const unsigned char *q, int n, int at, int *next)
{
    int label = 0, match = 1, jumped = 0, hops = 0;
    *next = -1;
    for (;;) {
        int len, k;
        if (at < 0 || at >= n) return -1;
        len = q[at];
        if ((len & 0xC0) == 0xC0) {                             /* the rest of the name is elsewhere */
            if (at + 1 >= n || ++hops > 8) return -1;
            if (!jumped) *next = at + 2;
            jumped = 1;
            at = (len & 0x3F) << 8 | q[at + 1];
            continue;
        }
        if (len & 0xC0) return -1;
        if (!len) {
            if (!jumped) *next = at + 1;
            return match && label == 2;
        }
        if (at + 1 + len > n) return -1;
        if (label >= 2 || len != (label ? 5 : 4)) match = 0;
        else for (k = 0; k < len; k++) {
            int c = q[at + 1 + k];
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (c != nd_label[(label ? 6 : 1) + k]) match = 0;
        }
        label++;
        at += 1 + len;
    }
}

ND_FN int nd_put(unsigned char *out, int at, unsigned v, int bytes)
{
    while (bytes--) out[at++] = (unsigned char)(v >> 8 * bytes);
    return at;
}

/* the record: "navi.local" is ip (host order). legacy: a plain DNS asker (not port 5353) gets no cache-flush bit and 10 s */
ND_FN int nd_record(unsigned char *out, int at, uint32_t ip, int legacy)
{
    memcpy(out + at, nd_label, sizeof nd_label); at += (int)sizeof nd_label;
    at = nd_put(out, at, 1, 2);                                 /* A */
    at = nd_put(out, at, legacy ? 0x0001 : 0x8001, 2);          /* IN, cache flush: this is the only address */
    at = nd_put(out, at, legacy ? 10 : 120, 4);
    at = nd_put(out, at, 4, 2);
    return nd_put(out, at, ip, 4);
}

/* to everyone, unasked: after getting an address (twice, a second apart) */
ND_FN int nd_announce(uint32_t ip, unsigned char *out)
{
    memset(out, 0, 12);
    out[2] = 0x84;                                              /* answer, authoritative */
    out[7] = 1;
    return nd_record(out, 12, ip, 0);
}

/* The answer to the question q (n bytes) in out[ND_MAX]: its length, 0 = not for us.
 * legacy: it came from another port than 5353, the answer goes back there with the question in it.
 * *unicast: the asker allows an answer straight to it (QU) */
ND_FN int nd_answer(const unsigned char *q, int n, uint32_t ip, int legacy, unsigned char *out, int *unicast)
{
    int count, at = 12, want = 0, qu = 0, k;
    *unicast = 0;
    if (n < 12 || (q[2] & 0x80) || (q[2] & 0x78) || !ip) return 0;    /* an answer, or not a plain question */
    count = q[4] << 8 | q[5];
    if (count > 16) return 0;
    for (k = 0; k < count; k++) {
        int next, type, cls, is = nd_name(q, n, at, &next);
        if (is < 0 || next < 0 || next + 4 > n) return 0;
        type = q[next] << 8 | q[next + 1];
        cls = q[next + 2] << 8 | q[next + 3];
        if (is && (type == 1 || type == 255) && (cls & 0x7FFF) == 1) { want = 1; if (cls & 0x8000) qu = 1; }
        at = next + 4;
    }
    if (!want) return 0;
    memset(out, 0, 12);
    if (legacy) { out[0] = q[0]; out[1] = q[1]; out[5] = 1; }   /* its number, and the question again */
    out[2] = 0x84;
    out[7] = 1;
    at = 12;
    if (legacy) {
        memcpy(out + at, nd_label, sizeof nd_label); at += (int)sizeof nd_label;
        at = nd_put(out, at, 1, 2);
        at = nd_put(out, at, 1, 2);
    }
    *unicast = qu;
    return nd_record(out, at, ip, legacy);
}

#endif
