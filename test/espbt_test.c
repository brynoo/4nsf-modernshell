/* espbt_test - ESP32 over Bluetooth SPP (docs/architecture.md): transport decisions on the Garmin side
 * and the ESP32 sketch's line builder (esp32/ms_esp32_spp/msline.h) against esplink.c */
#include "../src/espbt.h"
#include "../src/esplink.h"
#include "../esp32/ms_esp32_pan_live/main/msline.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static char sent[2048];
void esp_send(const char *line, int length) { strncat(sent, line, sizeof sent - strlen(sent) - 1); (void)length; }

int main(void)
{
    static const unsigned char esp_addr[6] = { 1, 2, 3, 4, 5, 6 }, phone[6] = { 9, 9, 9, 9, 9, 9 };
    char names[4][48] = { "iPhone", "Kopfhoerer", "ms-esp32 Auto", "MS-ESP" };
    char line[300], mine[300];
    int k, len, total, pieces;
    unsigned now = 1000;

    /* which paired device is the ESP32 */
    CHECK(espbt_name_matches("MS-ESP32"));
    CHECK(espbt_name_matches("ms-esp32-2"));
    CHECK(!espbt_name_matches("MS-ESP"));
    CHECK(!espbt_name_matches(NULL));
    CHECK(espbt_pick(4, (const char (*)[48])names) == 2);
    CHECK(espbt_pick(2, (const char (*)[48])names) == -1);

    /* connect attempts: not at once, back-off, never during a call, none while connected */
    espbt_init(now);
    CHECK(!espbt_should_try(now, 0, 0));
    now += 5000;
    CHECK(espbt_should_try(now, 0, 0));                   /* first attempt after 5 s */
    CHECK(!espbt_should_try(now + 4000, 0, 0));
    now += 5000;
    CHECK(espbt_should_try(now, 0, 0));
    CHECK(!espbt_should_try(now + 14000, 0, 0));          /* then 15 s */
    now += 15000;
    CHECK(!espbt_should_try(now, 1, 0));                  /* call: wait */
    CHECK(!espbt_should_try(now + 9000, 0, 0));
    CHECK(espbt_should_try(now + 10000, 0, 0));
    CHECK(espbt_delay_ms(99) == 300000);               /* slowest: every 5 min */
    espbt_on_state(1, esp_addr, now);
    CHECK(espbt.connected && espbt.connects == 1 && espbt.tries == 0);
    CHECK(!espbt_should_try(now + 600000, 0, 0));
    CHECK(espbt_is_esp_addr(esp_addr) && !espbt_is_esp_addr(phone) && !espbt_is_esp_addr(NULL));
    espbt_on_state(0, NULL, now);                      /* lost: again after 5 s */
    CHECK(!espbt.connected && espbt_is_esp_addr(esp_addr));
    CHECK(!espbt_should_try(now + 4000, 0, 0) && espbt_should_try(now + 5000, 0, 0));

    /* with music: two attempts, then not before a real pause (or a quarter of an hour) */
    espbt_init(now); now += 5000;
    CHECK(espbt_should_try(now, 0, 1)); now += 5000; CHECK(espbt_should_try(now, 0, 1));
    for (k = 0; k < 1000; k++) { now += 500; CHECK(!espbt_should_try(now, 0, k % 400 > 3)); }      /* songs with 2 s between them */
    CHECK(espbt.held);
    for (k = 0; k < 7; k++) { now += 500; CHECK(!espbt_should_try(now, 0, 0)); }
    now += 500; CHECK(espbt_should_try(now, 0, 0) && !espbt.held);
    now += 1000; espbt_should_try(now, 0, 1); now += 600000; CHECK(!espbt_should_try(now, 0, 1));
    now += 300000; CHECK(espbt_should_try(now, 0, 1));
    espbt_init(now - 5000); CHECK(espbt_should_try(now, 0, 1));        /* the button: at once, music or not */

    /* sending: a full line in pieces of at most 200 bytes, nothing lost */
    memset(line, 'x', 241);
    total = 0; pieces = 0;
    for (k = 0; (len = espbt_chunk(241, k)) > 0; k += len) { CHECK(len <= ESPBT_CHUNK && len < 254); total += len; pieces++; }
    CHECK(total == 241 && pieces == 2);
    CHECK(espbt_chunk(0, 0) == 0);

    /* the sketch builds the same lines as the Garmin side */
    {
        const char *f[] = { "spp-0.1", "0", "0" };
        int a = esp_build(line, sizeof line, "ESP", f, 3);
        int b = msline_build(mine, sizeof mine, "ESP,spp-0.1,0,0");
        CHECK(a == b && !strcmp(line, mine));
        CHECK(msline_build(mine, sizeof mine, "PING") == 9 && !strcmp(mine, "$PING*10\n"));
    }

    /* receiving on the Garmin: the module hands SPP data over in pieces of its own size */
    esp_init();
    msline_build(mine, sizeof mine, "ESP,spp-0.1,1,1");
    len = (int)strlen(mine);
    esp_rx(mine, 5, now);
    CHECK(!esp.seen);
    esp_rx(mine + 5, 7, now);
    esp_rx(mine + 12, len - 12, now);
    CHECK(esp.seen && esp.wlan == 1 && esp.internet == 1 && !strcmp(esp.version, "spp-0.1"));
    CHECK(esp_connected(now + 1000));

    /* the sketch reads what the Garmin sends: $PING from esp_tick, split anywhere */
    {
        msline_rx_t rx;
        char got[300];
        int lines = 0;
        memset(&rx, 0, sizeof rx);
        sent[0] = 0;
        esp_tick(now + 6000, 1, 10.0, 20.0, 50, 90);  /* POS + PING */
        for (k = 0; sent[k]; k++)
            if (msline_rx(&rx, sent[k], got, sizeof got)) {
                CHECK(msline_check(got));
                CHECK(!strncmp(got, "POS,", 4) || !strcmp(got, "PING") || !strncmp(got, "DEST", 4));
                lines++;
            }
        CHECK(lines >= 2);
        strcpy(got, "$PING*11");
        CHECK(!msline_check(got));                     /* wrong checksum */
    }

    /* music: $TRACK goes out once per change */
    sent[0] = 0;
    esp_set_track("Artist", "Song, Teil 1", "Album");
    esp_tick(now + 7000, 0, 0, 0, 0, 0);
    CHECK(strstr(sent, "$TRACK,Artist,Song%2C Teil 1,Album*") != NULL);
    sent[0] = 0;
    esp_set_track("Artist", "Song, Teil 1", "Album");
    esp_tick(now + 7500, 0, 0, 0, 0, 0);
    CHECK(strstr(sent, "TRACK") == NULL);

    /* $NOW from Spotify */
    CHECK(msline_build(mine, sizeof mine, "NOW,7,Artist,Song%2C Teil 1,Album,1,1234,200000") > 0);
    esp_rx(mine, (int)strlen(mine), now);
    CHECK(esp.now_valid && esp.now_id == 7 && esp.now_playing == 1 && esp.now_len_ms == 200000);
    CHECK(!strcmp(esp.now_title, "Song, Teil 1"));

    /* a cover of 1000 bytes in $IMG lines, as the sketch sends it */
    {
        static unsigned char jpeg[1000];
        char b64[200], body[260];
        int size = (int)sizeof jpeg, lines = (size + ESP_IMG_CHUNK - 1) / ESP_IMG_CHUNK, n, got;
        const unsigned char *c;
        for (k = 0; k < size; k++) jpeg[k] = (unsigned char)(k * 7 + 3);
        CHECK(esp_base64_decode("TWFu", (unsigned char *)b64, 10) == 3 && !memcmp(b64, "Man", 3));
        CHECK(esp_base64_decode("TW=", (unsigned char *)b64, 10) == 1);
        CHECK(esp_base64_decode("T?Fu", (unsigned char *)b64, 10) == -1);
        for (n = 1; n <= lines; n++) {
            int off = (n - 1) * ESP_IMG_CHUNK, part = size - off < ESP_IMG_CHUNK ? size - off : ESP_IMG_CHUNK;
            esp_base64_encode(jpeg + off, part, b64, sizeof b64);
            snprintf(body, sizeof body, "IMG,7,%d,%d,%d,%s", n, lines, size, b64);
            len = msline_build(mine, sizeof mine, body);
            CHECK(len > 0 && len <= ESP_LINE_MAX);
            esp_rx(mine, len, now);
            if (n < lines) CHECK(esp.img_ready_id == 0);
        }
        c = esp_cover(&got);
        CHECK(esp.img_ready_id == 7 && c && got == size && !memcmp(c, jpeg, size));
        CHECK(!strcmp(esp.img_title, "Song, Teil 1"));

        /* a lost line: the new cover is dropped, the old one stays */
        esp_base64_encode(jpeg, ESP_IMG_CHUNK, b64, sizeof b64);
        snprintf(body, sizeof body, "IMG,8,1,%d,%d,%s", lines, size, b64);
        len = msline_build(mine, sizeof mine, body); esp_rx(mine, len, now);
        snprintf(body, sizeof body, "IMG,8,3,%d,%d,%s", lines, size, b64);
        len = msline_build(mine, sizeof mine, body); esp_rx(mine, len, now);
        CHECK(esp.img_bad == 1 && esp.img_ready_id == 7 && esp_cover(NULL) != NULL);

        /* too big */
        snprintf(body, sizeof body, "IMG,9,1,1,%d,%s", ESP_IMG_MAX + 1, b64);
        len = msline_build(mine, sizeof mine, body); esp_rx(mine, len, now);
        CHECK(esp.img_bad == 2 && esp.img_ready_id == 7);
    }

    if (fails) { printf("espbt: %d failures\n", fails); return 1; }
    printf("espbt: all ok\n");
    return 0;
}
