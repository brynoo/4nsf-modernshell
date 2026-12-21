/* esplink_test - protocol of docs/architecture.md, Garmin side, on the Mac */
#include "../src/esplink.h"

#include <stdio.h>
#include <string.h>

static char sent[4096];
static int fails;

void esp_send(const char *line, int length)
{
    strncat(sent, line, sizeof sent - strlen(sent) - 1);
    (void)length;
}

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* a line as the ESP32 would build it */
static void feed(const char *type, const char *const *f, int n, unsigned now)
{
    char line[300];
    int len = esp_build(line, sizeof line, type, f, n);
    esp_rx(line, len, now);
}

int main(void)
{
    char line[300];
    int len, id;

    /* building and checksum: $PING*CS, CS = XOR of "PING" */
    len = esp_build(line, sizeof line, "PING", NULL, 0);
    CHECK(len == 9 && !strcmp(line, "$PING*10\n"));
    {   /* escaping: a comma inside a field */
        const char *f[] = { "7", "Bahnhofstr. 1, Bremen" };
        esp_build(line, sizeof line, "FIND", f, 2);
        CHECK(strstr(line, "Bahnhofstr. 1%2C Bremen") != NULL);
        strcpy(line, "a%2Cb%25c");
        CHECK(esp_unescape(line) == 5 && !strcmp(line, "a,b%c"));
    }

    esp_init();
    sent[0] = 0;
    /* hello until the ESP answers, position every 5 s, ping */
    esp_tick(10000, 1, 53.07930, 8.80170, 30, 90);
    CHECK(strstr(sent, "$HELLO,ms,0.7*") != NULL);
    CHECK(strstr(sent, "$POS,53.07930,8.80170,30,90*") != NULL);
    CHECK(strstr(sent, "$PING*10") != NULL);
    CHECK(!esp_connected(10000));
    {
        const char *f[] = { "0.1", "1", "1" };
        feed("ESP", f, 3, 11000);
    }
    CHECK(esp_connected(11000) && esp.wlan == 1 && esp.internet == 1 && !strcmp(esp.version, "0.1"));
    CHECK(!esp_connected(57000) && esp_connected(30000));

    /* a bad checksum is dropped, noise before the $ too */
    esp_rx("boot: rst:0x1\r\n$ESP,0.1,0,0*00\n", 31, 12000);
    CHECK(esp.wlan == 1 && esp.bad_lines == 1);

    /* search: two hits, an old id is ignored */
    sent[0] = 0;
    id = esp_find("Rathaus");
    CHECK(esp.find_busy && strstr(sent, "$FIND,") && strstr(sent, ",Rathaus*"));
    {
        char ids[8], old[8];
        sprintf(ids, "%d", id); sprintf(old, "%d", id - 1);
        {
            const char *f1[] = { old, "1", "1", "1.0", "2.0", "Alt", "" };
            const char *a[] = { ids, "1", "2", "53.07580", "8.80720", "Rathaus Bremen", "Am Markt 21, 28195 Bremen" };
            const char *b[] = { ids, "2", "2", "53.55000", "9.99200", "Rathaus Hamburg", "Rathausmarkt 1" };
            feed("HIT", f1, 7, 13000);
            CHECK(esp.hit_count == 0);
            feed("HIT", a, 7, 13000);
            CHECK(esp.hit_count == 1 && esp.find_busy);
            feed("HIT", b, 7, 13000);
        }
    }
    CHECK(esp.hit_count == 2 && !esp.find_busy);
    CHECK(!strcmp(esp.hits[0].extra, "Am Markt 21, 28195 Bremen"));
    CHECK(esp.hits[1].lat > 53.549 && esp.hits[1].lat < 53.551);

    /* traffic: list of two replaces, "0 of 0" clears */
    {
        const char *a[] = { "1", "2", "53.1", "8.9", "1", "15", "A1", "Stau zwischen Bremen-Arsten und Brinkum" };
        const char *b[] = { "2", "2", "53.2", "8.7", "2", "0", "A27", "Baustelle" };
        feed("TRF", a, 8, 14000);
        CHECK(esp.trf_count == 0);                       /* only complete lists count */
        feed("TRF", b, 8, 14000);
        CHECK(esp.trf_count == 2 && esp.trf[0].delay_min == 15 && esp_take_traffic_news() && !esp_take_traffic_news());
        feed("TRF", b, 8, 14100);                        /* the same list again: no news */
        {
            const char *z[] = { "0", "0" };
            feed("TRF", z, 2, 15000);
        }
        CHECK(esp.trf_count == 0 && esp_take_traffic_news());
    }

    /* fuel and weather */
    {
        char ids[8];
        id = esp_fuel("e10");
        sprintf(ids, "%d", id);
        {
            const char *a[] = { ids, "1", "1", "53.08", "8.81", "1.689", "Tankstelle Mitte", "1" };
            feed("PRICE", a, 8, 16000);
        }
        CHECK(esp.price_count == 1 && esp.prices[0].price_milli == 1689 && !esp.fuel_busy);
        {
            const char *w[] = { "-2.5", "71", "Leichter Schnee" };
            feed("WX", w, 3, 16000);
        }
        CHECK(esp.wx_valid && esp.wx_temp_tenths == -25 && !strcmp(esp.wx_text, "Leichter Schnee"));
    }

    /* destination: sent once, cleared once */
    sent[0] = 0;
    esp_set_destination(1, 53.07580, 8.80720);
    esp_tick(17000, 0, 0, 0, 0, 0);
    esp_tick(17500, 0, 0, 0, 0, 0);
    CHECK(strstr(sent, "$DEST,53.07580,8.80720*") != NULL);
    {
        char *first = strstr(sent, "$DEST,"), *second = first ? strstr(first + 1, "$DEST,") : NULL;
        CHECK(first && !second);
    }
    sent[0] = 0;
    esp_set_destination(0, 0, 0);
    esp_tick(18000, 0, 0, 0, 0, 0);
    CHECK(strstr(sent, "$DEST,-*") != NULL);

    /* the same title after a short gap (a call) is not sent again; a gap of over a minute is told */
    esp_set_track("A", "Song", ""); esp_tick(18100, 0, 0, 0, 0, 0);
    CHECK(strstr(sent, "$TRACK,A,Song,") != NULL);
    sent[0] = 0;
    esp_set_track("", "", ""); esp_tick(18200, 0, 0, 0, 0, 0);
    esp_set_track("A", "Song", ""); esp_tick(18300, 0, 0, 0, 0, 0);
    CHECK(strstr(sent, "$TRACK") == NULL);
    esp_set_track("", "", ""); esp_tick(79000, 0, 0, 0, 0, 0);
    esp_set_track("", "", ""); esp_tick(79100, 0, 0, 0, 0, 0);
    CHECK(strstr(sent, "$TRACK,,,") != NULL);

    /* a too long line is dropped, the next one still works */
    {
        char big[400];
        memset(big, 'x', sizeof big);
        big[0] = '$'; big[sizeof big - 1] = '\n';
        esp_rx(big, sizeof big, 19000);
        {
            const char *f[] = { "0.1", "0", "0" };
            feed("ESP", f, 3, 19000);
        }
        CHECK(esp.wlan == 0);
    }

    printf(fails ? "esplink: %d FAILED\n" : "esplink: all ok\n", fails);
    return fails != 0;
}
