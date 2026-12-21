/* espcover_test - a real JPEG goes through $IMG lines and is decoded for the music screen */
#include "../src/espcover.h"
#include "../src/esplink.h"
#include "../src/player.h"
#include "../esp32/ms_esp32_pan_live/main/coverpack.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

void esp_send(const char *line, int length) { (void)line; (void)length; }
FILE *plat_fopen(const char *path) { return fopen(path, "rb"); }

static void send(const char *type, const char *const *f, int n)
{
    char line[ESP_LINE_MAX + 8];
    int len = esp_build(line, sizeof line, type, f, n);
    esp_rx(line, len, 1000);
}

/* a packed picture of one grey, brighter to the right by `step` per 16 pixels */
static int packed(unsigned char *out, int side, int grey, int step)
{
    static cp_t c;
    short a[64];
    unsigned char q[2][64];
    int x, y, k, n = (side + 15) / 16;
    memset(&c, 0, sizeof c); cp_start(&c); cp_open(&c.c, out + 3, 4000, 1);
    out[0] = 'C'; out[1] = (unsigned char)(side / 4); out[2] = 80;
    cp_quant(80, q);
    for (y = 0; y < n; y++) for (x = 0; x < n; x++) for (k = 0; k < 6; k++) {
        memset(a, 0, sizeof a);
        if (k < 4) a[0] = (short)((grey + x * step - 128) * 8 / q[0][0]);
        cp_block(&c, k < 4 ? 0 : k - 3, k < 4 ? 2 * x + (k & 1) : x, k < 4 ? k >> 1 : 0, a);
    }
    return 3 + cp_close(&c.c);
}

static void pic(const char *key, const unsigned char *data, int size, const char *title)
{
    int at, k;
    for (at = 0; at < size; at += k) {
        char o[12], l[12], t[12];
        const char *f[5];
        k = size - at < 40 ? size - at : 40;
        sprintf(o, "%d", at); sprintf(l, "%d", k); sprintf(t, "%d", size);
        f[0] = key; f[1] = o; f[2] = l; f[3] = t; f[4] = title;
        send("PIC", f, at ? 4 : 5);
        esp_rx((const char *)data + at, k, 1000);
    }
}

int main(int argc, char **argv)
{
    static unsigned char jpeg[ESP_IMG_MAX];
    char b64[200], id[8], k_s[8], total_s[8], size_s[12];
    const char *now[] = { "5", "Artist", "Song", "Album", "1", "0", "180000" };
    const uint32_t *px;
    uint32_t tint = 0;
    FILE *f = fopen(argc > 1 ? argv[1] : "test/data/cover300.jpg", "rb");
    int size, lines, k;

    CHECK(f != NULL);
    if (!f) return 1;
    size = (int)fread(jpeg, 1, sizeof jpeg, f);
    fclose(f);
    lines = (size + ESP_IMG_CHUNK - 1) / ESP_IMG_CHUNK;

    esp_init();
    CHECK(!espcover_update() && !espcover_for("Song", NULL));
    send("NOW", now, 7);
    sprintf(id, "5"); sprintf(total_s, "%d", lines); sprintf(size_s, "%d", size);
    for (k = 1; k <= lines; k++) {
        int off = (k - 1) * ESP_IMG_CHUNK, part = size - off < ESP_IMG_CHUNK ? size - off : ESP_IMG_CHUNK;
        const char *fields[5];
        esp_base64_encode(jpeg + off, part, b64, sizeof b64);
        sprintf(k_s, "%d", k);
        fields[0] = id; fields[1] = k_s; fields[2] = total_s; fields[3] = size_s; fields[4] = b64;
        send("IMG", fields, 5);
    }
    CHECK(esp.img_ready_id == 5);
    CHECK(espcover_update() == 1);
    CHECK(espcover_update() == 0);                      /* decoded once */
    px = espcover_for("Song", &tint);
    CHECK(px != NULL && tint != 0);
    if (px) {   /* the test picture is a gradient: red grows to the right, green downwards */
        CHECK((px[0] >> 16 & 0xFF) < 40 && (px[PL_COVER - 1] >> 16 & 0xFF) > 200);
        CHECK((px[(PL_COVER - 1) * PL_COVER] >> 8 & 0xFF) > 200);
    }
    CHECK(espcover_for("song - Remastered 2011", NULL) != NULL);
    CHECK(espcover_for("Song (feat. X)", NULL) != NULL);
    CHECK(espcover_for("", NULL) != NULL);              /* phone sent no title: show it */
    CHECK(espcover_for("Other Song", NULL) == NULL);    /* old cover for a new song: not shown */
    CHECK(!espcover_title_matches("Song", "Songs"));

    /* packed covers: first a quick one, then the sharp one; the next song's cover is here before the song */
    {
        static unsigned char d[4100];
        char key[8], name[24];
        const char *cov[] = { "A1", "Album mate" };
        int n = packed(d, 56, 100, 0);
        pic("A1", d, n, "First");
        CHECK(espcover_for("First", &tint) && espcover_for("Other", NULL) == NULL);
        espcover_for("First", NULL); espcover_update();
        n = packed(d, 200, 60, 10); CHECK(n > 20 && n < 600);
        pic("A1", d, n, "First");
        CHECK(espcover_update() == 1 && espcover_update() == 0);
        px = espcover_for("First", &tint);
        CHECK(px && (px[2] & 255) > 52 && (px[2] & 255) < 68 && (px[PL_COVER * 100 + 197] & 255) > 170 && (px[PL_COVER * 100 + 197] & 255) < 190);
        n = packed(d, 200, 200, 0); pic("B2", d, n, "Second");
        CHECK(espcover_update() == 0);                  /* nothing new for the song on the screen: no redraw */
        CHECK(espcover_for("First", NULL) == px);
        px = espcover_for("Second", NULL); CHECK(px && (px[5000] & 255) > 192);
        send("COV", cov, 2); CHECK(esp.pic_hits == 1);  /* same album: only the number comes */
        px = espcover_for("Album mate", NULL); CHECK(px && (px[2] & 255) < 68);
        CHECK(esp.img_bad == 0);
        for (k = 0; k < ESP_PICS + 5; k++) { sprintf(key, "%X", 0x100 + k); sprintf(name, "Song number %d", k); pic(key, d, n, name); espcover_for("First", NULL); }
        CHECK(espcover_for("First", NULL) && !espcover_for("Song number 0", NULL) && espcover_for("Song number 27", NULL));      /* the ones not used go first */
        d[4] ^= 0x5A; d[9] ^= 0x33; d[1] = 0; pic("C3", d, n, "Broken"); espcover_update(); CHECK(!espcover_for("Broken", NULL));
        send("PIC", (const char *[]){ "D4", "0", "13000", "13000" }, 4); CHECK(esp.img_bad == 1);    /* too big: not taken */
        {   /* from 0.7 on a sharp cover may have up to 11000 bytes: kept whole */
            static unsigned char big[11000];
            int m, found = 0;
            for (m = 0; m < (int)sizeof big; m++) big[m] = (unsigned char)(m * 7 + 3);
            big[0] = 'C';
            pic("E5", big, (int)sizeof big, "Big one");
            for (m = 0; m < ESP_PICS; m++) if (esp_pics[m].key == 0xE5 && esp_pics[m].size == (int)sizeof big && !memcmp(esp_pics[m].data, big, sizeof big)) found = 1;
            CHECK(found && esp.img_bad == 1);
        }
    }

    if (fails) { printf("espcover: %d failures\n", fails); return 1; }
    printf("espcover: all ok (%d bytes in %d lines)\n", size, lines);
    return 0;
}
