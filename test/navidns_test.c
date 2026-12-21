/* navidns_test - the "navi.local" answers of the ESP32 (esp32/.../main/navidns.h), byte by byte */
#include "../esp32/ms_esp32_pan_live/main/navidns.h"
#include <stdio.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* a question as Safari's resolver sends it: id 0, one question */
static int question(unsigned char *q, const char *name, int type, int cls)
{
    int at = 12;
    const char *p = name;
    memset(q, 0, 12);
    q[5] = 1;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        q[at++] = (unsigned char)len; memcpy(q + at, p, len); at += len;
        p += len + (dot != NULL);
    }
    q[at++] = 0;
    q[at++] = (unsigned char)(type >> 8); q[at++] = (unsigned char)type;
    q[at++] = (unsigned char)(cls >> 8); q[at++] = (unsigned char)cls;
    return at;
}

int main(void)
{
    unsigned char q[300], a[ND_MAX];
    const uint32_t ip = 0xAC140A03;                    /* 172.20.10.3 */
    int n, m, uni, next;

    /* the plain case: an A question, answered to everyone with the address and the cache-flush bit */
    n = question(q, "navi.local", 1, 1);
    m = nd_answer(q, n, ip, 0, a, &uni);
    CHECK(m == 12 + 12 + 10 + 4 && !uni);
    CHECK(a[0] == 0 && a[1] == 0 && a[2] == 0x84 && a[3] == 0 && a[5] == 0 && a[7] == 1);
    CHECK(!memcmp(a + 12, "\4navi\5local", 12));
    CHECK(a[24] == 0 && a[25] == 1 && a[26] == 0x80 && a[27] == 1 && a[31] == 120 && a[33] == 4);
    CHECK(a[34] == 172 && a[35] == 20 && a[36] == 10 && a[37] == 3);
    CHECK(m <= ND_MAX);

    /* any case, ANY type, "answer me directly" */
    n = question(q, "NaVi.LOCAL", 255, 0x8001);
    m = nd_answer(q, n, ip, 0, a, &uni);
    CHECK(m == 38 && uni);

    /* other names and types: no answer */
    n = question(q, "navis.local", 1, 1); CHECK(!nd_answer(q, n, ip, 0, a, &uni));
    n = question(q, "navi.local.x", 1, 1); CHECK(!nd_answer(q, n, ip, 0, a, &uni));
    n = question(q, "navi", 1, 1); CHECK(!nd_answer(q, n, ip, 0, a, &uni));
    n = question(q, "iphone.local", 1, 1); CHECK(!nd_answer(q, n, ip, 0, a, &uni));
    n = question(q, "navi.local", 28, 1); CHECK(!nd_answer(q, n, ip, 0, a, &uni));        /* AAAA: no IPv6 */
    n = question(q, "navi.local", 1, 1); CHECK(!nd_answer(q, n, 0, 0, a, &uni));          /* no address yet */
    n = question(q, "navi.local", 1, 1); q[2] = 0x84; CHECK(!nd_answer(q, n, ip, 0, a, &uni));   /* an answer itself */

    /* a plain DNS asker (not port 5353): its id, the question again, no cache flush, 10 s */
    n = question(q, "navi.local", 1, 1); q[0] = 0x12; q[1] = 0x34;
    m = nd_answer(q, n, ip, 1, a, &uni);
    CHECK(m == 12 + 16 + 26 && a[0] == 0x12 && a[1] == 0x34 && a[5] == 1 && a[7] == 1);
    CHECK(!memcmp(a + 12, "\4navi\5local\0\0\1\0\1", 16) && a[28 + 14] == 0 && a[28 + 15] == 1 && a[28 + 19] == 10);
    CHECK(m <= ND_MAX);

    /* the second question points back into the first one: found through the pointer */
    n = question(q, "iphone.local", 1, 1);
    q[5] = 2;
    q[n++] = 4; memcpy(q + n, "navi", 4); n += 4; q[n++] = 0xC0; q[n++] = 12 + 7;   /* "navi" + pointer to "local" */
    q[n++] = 0; q[n++] = 1; q[n++] = 0; q[n++] = 1;
    CHECK(nd_answer(q, n, ip, 0, a, &uni) == 38);

    /* broken questions: nothing, and nothing read past the end */
    n = question(q, "navi.local", 1, 1);
    CHECK(!nd_answer(q, n - 1, ip, 0, a, &uni));
    CHECK(!nd_answer(q, 11, ip, 0, a, &uni));
    q[12] = 0xC0; q[13] = 12;                           /* a pointer to itself */
    CHECK(!nd_answer(q, n, ip, 0, a, &uni));
    q[12] = 60;                                         /* a label longer than the packet */
    CHECK(nd_name(q, n, 12, &next) == -1);
    n = question(q, "navi.local", 1, 1); q[5] = 200;    /* 200 questions said, one there */
    CHECK(!nd_answer(q, n, ip, 0, a, &uni));

    /* the announcement */
    m = nd_announce(ip, a);
    CHECK(m == 38 && a[2] == 0x84 && a[7] == 1 && a[5] == 0 && a[34] == 172 && a[37] == 3);

    printf(fails ? "navidns: %d FAILED\n" : "navidns: all ok\n", fails);
    return fails != 0;
}
