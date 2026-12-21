/* preview_mac - renders the shell's screens to PNG files on the Mac.
 * No device and no emulator needed. Usage: preview <font dir> <music dir> <out dir>
 * The Bluetooth stack and the sound output are simulated here; the music library is read
 * from <music dir> with the same code as on the unit (tags, covers). */
#include "gfx.h"
#include "media.h"
#include "ui.h"
#include "drive.h"
#include <unistd.h>
#include "webradio.h"
#include "audiosm.h"
#include "shellsvc.h"
#include "esplink.h"
#include "espcover.h"
#include "espbt.h"
#include "map.h"
#include "voice.h"
#include "bt.h"
#include "player.h"
#include "platform_file.h"

#include <dirent.h>
#include <time.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb_image_write.h"

static const char *out_dir;
static unsigned now_ms = 100000;

/* ---------------------------------------------------------------- platform stubs */

int platform_command(int cmd)
{
    printf("  command %d\n", cmd);
    return cmd == CMD_EXIT || cmd == CMD_HAVE_NAVIT || cmd == CMD_DIAGNOSTICS_ON || cmd == CMD_DIAGNOSTICS_OFF || cmd == CMD_SAVE_SETTINGS;
}

#ifdef NAV_TEST                           /* test/nav_test.c: its own clock and its own main */
static unsigned test_ms;
void preview_set_ms(unsigned ms) { test_ms = ms; }
unsigned map_now_ms(void) { return test_ms; }
static unsigned real_ms(void)
#else
unsigned map_now_ms(void)
#endif
{ struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }

void plat_log(const char *fmt, ...)
{
    va_list ap;
    if (!getenv("SHELL_LOG")) return;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

int plat_thread(void (*fn)(void *), void *arg) { fn(arg); return 0; }
void plat_phase(const char *name) { (void)name; }

FILE *plat_fopen(const char *path)
{
    char p[512];
    size_t k;
    strncpy(p, path, sizeof p - 1); p[sizeof p - 1] = 0;
    for (k = 0; p[k]; k++) if (p[k] == '\\') p[k] = '/';
    return fopen(p, "rb");
}

int plat_list_dir(const char *dir, plat_dir_fn fn, void *ctx)
{
    char p[512];
    DIR *d;
    struct dirent *e;
    size_t k;
    strncpy(p, dir, sizeof p - 1); p[sizeof p - 1] = 0;
    for (k = 0; p[k]; k++) if (p[k] == '\\') p[k] = '/';
    if (!(d = opendir(p))) return -1;
    while ((e = readdir(d))) {
        char full[1024];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        snprintf(full, sizeof full, "%s/%s", p, e->d_name);
        if (stat(full, &st)) continue;
        fn(ctx, e->d_name, S_ISDIR(st.st_mode));
    }
    closedir(d);
    return 0;
}

const char *player_roots[2] = { NULL, NULL };
char player_data_dir[260] = "build/";

/* silent player: a clock */
static int pp_pos, pp_len = 214000, pp_paused, pp_open_flag;
int  pp_open(const char *path) { (void)path; pp_pos = 0; pp_paused = 0; pp_open_flag = 1; return 0; }
void pp_pause(int p) { pp_paused = p; }
void pp_stop(void) { pp_open_flag = 0; }
int  pp_seek(int ms) { pp_pos = ms; return 0; }
int  pp_position_ms(void) { return pp_pos; }
int  pp_duration_ms(void) { return pp_open_flag ? pp_len : 0; }
int  pp_ended(void) { return 0; }
void pp_sound_claim(int on) { printf("  sound claim %d\n", on); }
int vp_play(const char *path)
{
#ifdef NAV_TEST
    printf("  %3d m before, %3d km/h: %s\n", route.next_m, ui.car.speed_tenths / 10, strrchr(path, '/') + 1);
#else
    printf("  voice: %s\n", path);
#endif
    return 0;
}
int vp_busy(void) { return 0; }

/* simulated Bluetooth stack */
static const unsigned char phone_addr[6] = { 0xF0, 0x99, 0xB6, 0x12, 0x34, 0x56 };
void shp_send(int g, const unsigned char *d, int n) { (void)g; (void)d; (void)n; }
void shp_power_off(void) { printf("  power off\n"); }
void shp_suspend(void) { printf("  suspend\n"); }
void live_test_key(int index);
void nav_test_route(double lat, double lon, const char *name);
void esp_send(const char *line, int length) { (void)length; printf("  esp> %s", line); }

/* what the ESP32 would answer: lines built like the real one */
static void esp_says(const char *type, const char *const *f, int n)
{
    char line[300];
    int len = esp_build(line, sizeof line, type, f, n);
    esp_rx(line, len, now_ms);
}
void asp_lock_bap(void) {} void asp_unlock_bap(void) {} void asp_lock_notify(void) {} void asp_unlock_notify(void) {}
void asp_set_event(int c) { (void)c; } uint32_t asp_tick(void) { return now_ms; } void asp_wave_master(int on) { (void)on; }

void preview_calc(int left);
void btp_track_soon(void) { }
void btp_music_allow(void) { }
void pp_bt_claim(int on) { (void)on; }
void wrp_wake(void) {}
void plat_car_source(int source) { printf("  car radio source %d\n", source); }

/* ziele.txt / fahrten.txt: in build/drive-<name> (the preview starts without them unless a test wrote them) */
int plat_load_text(const char *name, char *buf, int size)
{
    char path[256];
    FILE *f;
    int n;
    snprintf(path, sizeof path, "build/drive-%s", name);
    if (!(f = fopen(path, "rb"))) return -1;
    n = (int)fread(buf, 1, size - 1, f);
    fclose(f);
    buf[n < 0 ? 0 : n] = 0;
    return n;
}
int plat_save_text(const char *name, const char *text)
{
    char path[256];
    FILE *f;
    snprintf(path, sizeof path, "build/drive-%s", name);
    if (!(f = fopen(path, "wb"))) return 0;
    fputs(text, f);
    fclose(f);
    return 1;
}
void plat_voice_assist(int on) { printf("  voice assistant %d\n", on); }
void btp_mic_apply(int always) { printf("  mic %d %d (%d)\n", settings.mic_level, settings.mic_ns, always); }
void btp_dial(const char *n) { printf("  dial %s\n", n); bt_on_profile(1, phone_addr, HFP_OUTGOING, now_ms); }
void btp_answer(void) { bt_on_profile(1, phone_addr, HFP_ACTIVE, now_ms); }
void btp_reject(void) { bt_on_profile(1, phone_addr, HFP_CONNECTED, now_ms); }
void btp_hangup(void) { bt_on_profile(1, phone_addr, HFP_CONNECTED, now_ms); }
void btp_redial(void) {}
void btp_dtmf(char c) { printf("  dtmf %c\n", c); }
void btp_mute(int on) { (void)on; }
void btp_audio_to_phone(int on) { (void)on; }
void btp_phonebook_download(void) {}
void btp_calllog_download(void) {}
void btp_connect(int i, int p) { printf("  connect %d profile %d\n", i, p); }
void btp_disconnect(const unsigned char a[6]) { (void)a; }
void btp_forget(int i) { printf("  btp_forget %d\n", i); }
void btp_search(int on) { (void)on; }
void btp_pair(int i) { (void)i; }
void btp_pair_reply(int k, int a) { (void)k; (void)a; }
void btp_visible(int on) { (void)on; }
void btp_stack_reconnect_off(void) {}
const char *btp_dun_test(void) { return "DUN-Test"; }
const char *btp_pan_dhcp_test(void) { return "PAN 1 DHCP"; }
const char *btp_pan_test(void) { return "PAN-Test"; }
int btp_pan_state(void) { return 0; }
int btp_stack_settled(void) { return 1; }
void btp_dun_dial(void) {}
const char *btp_com12_test(void) { return "COM12"; }
const char *pinfind_next(void) { return "GPIO 14 blinkt"; }
void pinfind_stop(void) {}
void pinfind_tick(void) {}
int pinfind_pin(void) { return -1; }
void pinfind_auto_tick(int secs) { (void)secs; }
void btp_avrcp(int c) { printf("  avrcp %d\n", c); }
void btp_refresh_paired(void) {}
void btp_sound_claim(int on) { printf("  call sound claim %d\n", on); }

static void contact(const char *last, const char *first, const char *t1, const char *n1, const char *t2, const char *n2)
{
    const char *f[12] = { last, first, "", "", "", "", "", "", "", "", "", "" };
    const char *a[2] = { n1, n2 }, *b[2] = { t1, t2 };
    bt_on_contact(f, n2 ? 2 : 1, a, b);
}

void btp_phonebook_read(void)
{
    bt_on_contacts_begin();
    contact("Albrecht", "Jonas", "CELL", "+49 171 2345678", NULL, NULL);
    contact("Bauer", "Lena", "CELL", "+49 160 9876543", "HOME", "089 123456");
    contact("Celik", "Deniz", "CELL", "+49 152 1112223", NULL, NULL);
    contact("Dietrich", "Hannah", "WORK", "+49 30 5556667", NULL, NULL);
    contact("Engel", "Paul", "CELL", "+49 176 4445556", NULL, NULL);
    contact("Fischer", "Mia", "CELL", "+49 157 3334445", "WORK", "+49 711 222333");
    contact("Graf", "Elias", "CELL", "+49 170 1231231", NULL, NULL);
    contact("Hoffmann", "Sophie", "HOME", "06221 778899", NULL, NULL);
    contact("Ivanova", "Katja", "CELL", "+49 162 7778889", NULL, NULL);
    contact("Jung", "Felix", "CELL", "+49 173 6665554", NULL, NULL);
    contact("Kr\xC3\xBCger", "Anna", "CELL", "+49 151 2223334", NULL, NULL);
    contact("Lehmann", "Tim", "CELL", "+49 159 8887776", NULL, NULL);
    contact("", "Mama", "CELL", "+49 171 9998887", "HOME", "07031 445566");
    contact("", "Mama Arbeit", "WORK", "+49 7031 445", NULL, NULL);
    contact("", "Opa Karl", "HOME", "07031 111", "CELL", "+49 171 222");
    contact("", "Werkstatt Autohaus", "WORK", "+49 7031 12345", NULL, NULL);
    contact("\xC3\x96zdemir", "Can", "CELL", "+49 155 1010101", NULL, NULL);
    contact("Zimmermann", "Lea", "CELL", "+49 178 2020202", NULL, NULL);
    bt_on_contacts_end(1);
}

/* ---------------------------------------------------------------- image output */

static unsigned char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    unsigned char *data;
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    data = malloc((size_t)n);
    if (fread(data, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "cannot read %s\n", path); exit(1); }
    fclose(f);
    return data;
}

/* the unit shows 16-bit colour (RGB565): reduce like the device will */
static void to_rgb565_look(unsigned char *rgb, color_t c)
{
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    r = (r >> 3) << 3; g = (g >> 2) << 2; b = (b >> 3) << 3;
    rgb[0] = (unsigned char)(r | r >> 5); rgb[1] = (unsigned char)(g | g >> 6); rgb[2] = (unsigned char)(b | b >> 5);
}

static void settle(void)                /* lets thumbnails load like the unit's timer would */
{
    int k;
    for (k = 0; k < 30; k++) { ui_draw(); player_tick(now_ms); }
}

static void shot(const char *name)
{
    static unsigned char img1[GFX_W * GFX_H * 3], img2[GFX_W * 2 * GFX_H * 2 * 3];
    char path[512];
    int x, y;

    ui.now_ms = now_ms;
    bt_tick(now_ms);
    settle();
    ui_draw();
    for (y = 0; y < GFX_H; y++)
        for (x = 0; x < GFX_W; x++) {
            unsigned char *p = &img1[(y * GFX_W + x) * 3];
            to_rgb565_look(p, gfx_fb[y * GFX_W + x]);
            memcpy(&img2[((2 * y) * GFX_W * 2 + 2 * x) * 3], p, 3);
            memcpy(&img2[((2 * y) * GFX_W * 2 + 2 * x + 1) * 3], p, 3);
            memcpy(&img2[((2 * y + 1) * GFX_W * 2 + 2 * x) * 3], p, 3);
            memcpy(&img2[((2 * y + 1) * GFX_W * 2 + 2 * x + 1) * 3], p, 3);
        }
    snprintf(path, sizeof path, "%s/%s.png", out_dir, name);
    stbi_write_png(path, GFX_W, GFX_H, 3, img1, GFX_W * 3);
    snprintf(path, sizeof path, "%s/%s@2x.png", out_dir, name);
    stbi_write_png(path, GFX_W * 2, GFX_H * 2, 3, img2, GFX_W * 2 * 3);
    printf("%s\n", path);
}
#ifdef NAV_TEST
void preview_shot(const char *path)                  /* what is drawn now, at twice the size */
{
    static unsigned char px[GFX_W * 2 * GFX_H * 2 * 3];
    int px_x, px_y;
    for (px_y = 0; px_y < GFX_H * 2; px_y++) for (px_x = 0; px_x < GFX_W * 2; px_x++) {
        color_t c = gfx_fb[px_y / 2 * GFX_W + px_x / 2];
        unsigned char *o = px + 3 * (px_y * GFX_W * 2 + px_x);
        o[0] = c >> 16; o[1] = c >> 8; o[2] = c;
    }
    stbi_write_png(path, GFX_W * 2, GFX_H * 2, 3, px, GFX_W * 2 * 3);
}
#endif

/* menu icon for the SEAT "more" list: 38x31, white on transparent */
static void write_menu_icon(void)
{
    static unsigned char rgba[38 * 31 * 4];
    char path[512];
    int x, y;
    gfx_noclip();
    gfx_clear(0x000000);
    gfx_round_rect(7, 3, 11, 11, 3, 0xFFFFFF);  gfx_round_rect(20, 3, 11, 11, 3, 0xFFFFFF);
    gfx_round_rect(7, 17, 11, 11, 3, 0xFFFFFF); gfx_round_rect(20, 17, 11, 11, 3, 0xFFFFFF);
    for (y = 0; y < 31; y++)
        for (x = 0; x < 38; x++) {
            unsigned char *p = &rgba[(y * 38 + x) * 4];
            p[0] = p[1] = p[2] = 255;
            p[3] = (unsigned char)(gfx_fb[y * GFX_W + x] & 255);
        }
    snprintf(path, sizeof path, "%s/ModernShell.png", out_dir);
    stbi_write_png(path, 38, 31, 4, rgba, 38 * 4);
    printf("%s\n", path);
}

static void tap(int x, int y) { ui_draw(); ui_touch_down(x, y); ui_touch_up(x, y); }
static void drag(int x, int y0, int y1)
{
    int k;
    ui_draw(); ui_touch_down(x, y0);
    for (k = 1; k <= 8; k++) { ui_touch_move(x, y0 + (y1 - y0) * k / 8); ui_draw(); }
    ui_touch_up(x, y1);
}

static void grid(void)                  /* to the app grid, wherever we are */
{
    int k;
    for (k = 0; k < 3 && ui_screen() != SCREEN_HOME; k++) tap(34, 240);
}

/* layout positions (see ui.c) */
#define DOCK_NAVI  34, 78
#define DOCK_MUSIC 34, 132
#define DOCK_PHONE 34, 186
#define DOCK_HOME  34, 240

#ifdef NAV_TEST
int preview_load_fonts(const char *dir)
{
    static const char *n[FONT_COUNT] = { "Inter-Regular", "Inter-Medium", "Inter-SemiBold", "Inter-Bold" };
    char path[512];
    int k;
    (void)real_ms;
    for (k = 0; k < FONT_COUNT; k++) {
        snprintf(path, sizeof path, "%s/%s.ttf", dir, n[k]);
        if (gfx_set_font(k, read_file(path))) return -1;
    }
    return 0;
}
int preview_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif

{
    static const char *files[FONT_COUNT] = { "Inter-Regular.ttf", "Inter-Medium.ttf", "Inter-SemiBold.ttf", "Inter-Bold.ttf" };
    char path[512];
    int k;

    if (argc != 4) { fprintf(stderr, "usage: %s <font dir> <music dir> <out dir>\n", argv[0]); return 2; }
    out_dir = argv[3];
    player_roots[0] = argv[2];
    for (k = 0; k < FONT_COUNT; k++) {
        snprintf(path, sizeof path, "%s/%s", argv[1], files[k]);
        if (gfx_set_font(k, read_file(path))) { fprintf(stderr, "bad font %s\n", path); return 1; }
    }

    /* sample values for the preview, not real data */
    ui_init();
    bt_init();
    player_init();
    ui.hour = 21; ui.minute = 34;
    strcpy(ui.temp_text, "4,5\xC2\xB0" "C");
    {   /* a car on the motorway */
        car_t *c = &ui.car;
        c->docked = 1;
        c->ignition_valid = 1; c->ignition = 1;
        c->rpm_valid = 1; c->rpm = 2350;
        c->coolant_valid = 1; c->coolant_c = 90;
        c->oil_valid = 1; c->oil_c = 97;
        c->speed_valid = 1; c->speed_tenths = 1184;
        c->outside_valid = 1; c->outside_tenths = 45;
        c->doors_valid = 1; c->doors = 0;
        c->now_valid = 1; c->consumption_now_tenths = 63; c->range_km = 412;
        c->trip_valid = 1; c->consumption_avg_tenths = 58; c->trip_km = 143; c->trip_min = 97; c->trip_avg_speed = 88;
        c->fuel_valid = 1; c->low_fuel = 0;
    }

    /* music library: scanned like on the unit */
    player_scan_start();
    while (pl.scanning) player_tick(now_ms);
    printf("library: %d tracks, %d albums, %d artists\n", pl.track_count, pl.album_count, pl.artist_count);

    /* Bluetooth: iPhone connected with phonebook and recent calls */
    {
        const char names[2][48] = { "iPhone von Alex", "Pixel 8" };
        const char addrs[2][18] = { "F0:99:B6:12:34:56", "3C:28:6D:AA:BB:CC" };
        bt_on_ready();
        bt_on_paired(2, names, addrs);
        bt_on_connected("iPhone von Alex", phone_addr);
        bt_on_profile(1, phone_addr, HFP_CONNECTED, now_ms - 10000);
        bt_on_profile(2, phone_addr, 3, now_ms);
        bt_on_profile(3, phone_addr, 3, now_ms);
        bt_on_connected("iPhone von Alex", phone_addr);
        bt.signal = 4; bt.battery = 3;
        bt.log_state = 1;
        bt_on_calllog(CALL_MISSED, "+49 160 9876543", "", "20261211T183012");
        bt_on_calllog(CALL_IN, "Mama", "+49 171 9998887", "20261211T120500");
        bt_on_calllog(CALL_OUT, "+49 7031 12345", "20261210T091500", "");
        bt_on_calllog(CALL_OUT, "+49 152 1112223", "", "20261209T174233");
        bt_on_calllog(CALL_IN, "+49 30 9999999", "", "20261208T081100");
        bt_on_calllog_end();
        bt_tick(now_ms);
    }

    /* music only from the phone (the SD card player is gone) */
    bt_on_track("Midnight City Drive", "Neon Avenue", "Nachtfahrt", 236000);
    bt_on_play_state(1, 83000);
    shot("01-dashboard");
    tap(DOCK_MUSIC);
    if (ui_screen() != SCREEN_MEDIA) printf("DOCK DOES NOT OPEN THE MUSIC\n");
    shot("08-music-bluetooth");
    {   /* the cover from the ESP32: $PIC and the JPEG behind it, as on the link */
        FILE *f = fopen("test/cover200.jpg", "rb");
        static unsigned char j[ESP_PIC_MAX];
        char line[160];
        int n = f ? (int)fread(j, 1, sizeof j, f) : 0, k, x;
        if (f) fclose(f);
        k = sprintf(line, "$PIC,1234,0,%d,%d,Midnight City Drive", n, n);
        for (x = 0, k = 1; line[k]; k++) x ^= (unsigned char)line[k];
        sprintf(line + k, "*%02X\n", x);
        esp_rx(line, (int)strlen(line), now_ms); esp_rx((const char *)j, n, now_ms);
        espcover_update(); ui_tick();
        if (!n || !espcover_for("Midnight City Drive", NULL)) printf("NO COVER FROM THE ESP32\n");
        shot("08b-music-cover");
        {   /* only the bar and the times drawn: must be the same picture as everything drawn */
            static color_t part[GFX_W * GFX_H];
            int y, w, h, q, bad = 0;
            for (k = 0; k < 12; k++) {
                ui_draw();
                now_ms += 1000; ui.now_ms = now_ms; bt_tick(now_ms);
                if (k == 5) bt_on_play_state(1, bt_position_ms(now_ms) + 61000);
                if (!ui_draw_progress(&x, &y, &w, &h)) { printf("PROGRESS NOT DRAWN %d\n", k); break; }
                memcpy(part, gfx_fb, sizeof part);
                ui_draw();
                for (q = 0; q < GFX_W * GFX_H; q++) bad += part[q] != gfx_fb[q];
            }
            printf("progress: %d rounds, %d pixels different, rectangle %d %d %d %d\n", k, bad, x, y, w, h);
        }
    }
    tap(DOCK_PHONE);
    tap(145, 27);                       /* recent calls */
    shot("09-phone-recent");
    tap(250, 100); shot("09b-anrufen-fragen");
    tap(150, 200);                      /* Abbrechen */
    tap(274, 27);                       /* contacts */
    shot("10-phone-contacts");
    {   /* contacts still coming: the bar above the list, then the empty list while downloading */
        int keep = bt.contact_count;
        bt.pb_state = 1; bt.pb_total = 812; bt.pb_rows = 340; bt.pb_since_ms = now_ms - 7000; bt.pb_downloading = 0;
        shot("10b-contacts-loading");
        bt.contact_count = 0; bt.pb_total = 0; bt.pb_rows = 0; bt.pb_downloading = 1; bt.pb_since_ms = now_ms - 31000;
        shot("10c-contacts-download");
        bt.contact_count = keep; bt.pb_state = 2;
    }
    tap(440, 160); shot("10d-buchstaben");          /* all letters */
    tap(80 + 32, 56 + 2 * 42 + 20);     /* M */
    shot("11-phone-contacts-letter");
    tap(440, 230); shot("11b-naechster-buchstabe");   /* one letter on */
    tap(145, 27); tap(274, 27);
    drag(200, 120, 260);                /* back to the top */
    tap(200, 80 + 48 * 1);              /* Lena Bauer: two numbers */
    shot("12-contact");
    tap(96, 28);                        /* back */
    tap(403, 27);                       /* keypad */
    {
        static const int digits[] = { 10, 0, 6, 1, 1, 2, 3, 4, 5, 6, 7, 8 };   /* 0 1 7 2 2 3 4 5 6 7 8 9 */
        for (k = 0; k < 12; k++) {
            int i = digits[k];
            tap(118 + (int)(76.7f * (i % 3)), 78 + 52 * (i / 3));
        }
    }
    shot("13-phone-keypad");

    /* incoming call */
    bt_on_caller("+49 171 9998887", "");
    bt_on_profile(1, phone_addr, HFP_INCOMING, now_ms);
    ui_tick();
    shot("14-call-incoming");
    tap(330, 216);                      /* answer */
    bt_on_profile(1, phone_addr, HFP_ACTIVE, now_ms);
    now_ms += 83000;
    ui.now_ms = now_ms; ui_tick();      /* connected: the call shrinks to the pill */
    tap(DOCK_HOME);
    shot("15a-call-pill-home");
    tap(DOCK_NAVI);
    shot("15b-call-pill-navi");
    tap(300, 26);                       /* tap the pill: full call screen */
    shot("15-call-active");
    tap(90, 212);                       /* mute */
    shot("16-call-muted");
    tap(165, 212);                      /* keys */
    shot("17-call-keys");
    tap(32, 30);                        /* back from keys */
    tap(32, 30);                        /* hide the call view */
    tap(DOCK_HOME);
    shot("18-dashboard-call-hidden");
    tap(452, 26);                       /* hang up on the pill */
    ui_tick();

    grid();
    shot("19-apps");
    tap(80 + 97 + 48, 57 + 120);        /* Bluetooth tile (6th) */
    shot("20-bluetooth");
    tap(442, 187 + 54);                 /* trash on the second device */
    shot("21-bluetooth-forget");
    tap(380, 241);            /* "Entfernen": must remove, not connect */
    printf("forget test done\n");
    shot("21b-bluetooth-removed");
    tap(440, 187 + 54 + 0);             /* cancel (the arrow button) */
    tap(393, 142);                      /* new device */
    bt_on_found(0, (const unsigned char *)"\x11\x22\x33\x44\x55\x66");
    bt_on_found_name(0, "Galaxy S24 von Lea");
    bt_on_found(1, (const unsigned char *)"\x11\x22\x33\x44\x55\x67");
    bt_on_found_name(1, "iPad");
    shot("22-pair-search");
    bt_on_pair_request(2, "Galaxy S24 von Lea", "482916");
    shot("23-pair-confirm");
    bt_pair_reply(0);
    tap(96, 28);                        /* back */

    grid();
    tap(80 + 48, 57 + 120);             /* Auto */
    shot("24-car");
    {   /* trip log (made-up drives) */
        void ui_test_car_page(int p);
        dr_trips_parse("T|12|18|7|30|23|31|61|258|82\nT|12|17|17|5|8|14|74|0|51\nT|0|0|7|28|24|33|59|0\n");
        ui_test_car_page(2); shot("24b-fahrten");
        /* fuel-saving page (made-up drive) */
        ui.car.gear_valid = 1; ui.car.gear = 3; ui.car.gear_rec = 4;
        ui.car.now_valid = 1; ui.car.cons_unit = 1; ui.car.consumption_now_tenths = 68;
        dr_eco.score = 78; dr_eco.shift_pct = 72; dr_eco.smooth_pct = 88; dr_eco.coast_pct = 11; dr_eco.moving_ms = 600000;
        ui_toast(""); now_ms += 4000; ui_test_car_page(3); shot("24c-sparen");
        dr_eco.score = -1; dr_eco.shift_pct = -1; dr_eco.moving_ms = 0; ui.car.gear_valid = 0; ui.car.now_valid = 0;
        ui_test_car_page(3); shot("24d-sparen-leer");
        ui_test_car_page(0);
    }
    grid();
    tap(80 + 97 * 2 + 48, 57 + 120);    /* Einstellungen */
    shot("25-settings");                /* the overview: six groups */
    tap(142, 106); shot("25a-set-navigation"); tap(96, 28);
    tap(274, 106); shot("25d-set-fahren"); tap(96, 28);
    tap(406, 106); shot("25e-set-telefon"); tap(96, 28);
    tap(274, 214); shot("25f-set-system"); tap(96, 28);
    {   /* the ESP32 page: first switched off, then everything running */
        char keep[16];
        esp_t keep_esp = esp;
        strcpy(keep, settings.esp_port);
        settings.esp_port[0] = 0;
        tap(142, 214);                      /* tile "ESP32-Datenmodul" */
        shot("25b-esp-off");
        strcpy(settings.esp_port, "bt");
        esp.seen = 0; espbt.connected = 0; shot("25h-esp-verbindet");
        espbt.connected = 1; shot("25i-esp-wartet-auf-daten");
        esp.seen = 1; strcpy(esp.version, "pan-0.9"); esp.wlan = esp.internet = 1; esp.rssi = -58; esp.up_s = 754;
        strcpy(esp.reset_why, "Spannung"); strcpy(esp.ip, "172.20.10.3");
        esp.links = 2; esp.last_rx_ms = now_ms - 2000;
        shot("25c-esp-online");
        strcpy(esp.version, "pan-1.6"); shot("25c2-esp-navi-local");    /* the name instead of the number */
        strcpy(esp.version, "pan-0.9");
        esp.internet = 0; esp.rssi = -78; shot("25g-esp-ohne-internet");
        strcpy(settings.esp_port, keep);
        espbt.connected = 0;
        esp = keep_esp;
        tap(96, 28);
    }
    grid();
    {   /* karaoke, with a made-up text */
        static const struct { int ms, end; const char *text, *words; } ly[] = {
            { 7000, 10000, "Der Blinker tickt im Regen", "0369" }, { 10500, 14000, "und die Stadt schl\xC3\xA4" "ft langsam ein", "" },
            { 14500, 19000, "Wir fahren noch ein St\xC3\xBC" "ck, bis das Radio leise wird und keiner mehr was sagt", "" },
            { 20000, 23000, "Nur ein Testlied, nur ein Testlied", "" }, { 24000, 25000, "", "" }, { 36000, 39000, "Und am Ende sind wir da", "" } };
        esp_t keep_esp = esp;
        int k, w;
        tap(80 + 97 * 3 + 48, 57);
        if (ui_screen() != SCREEN_KARAOKE) printf("NO KARAOKE PAGE\n");
        shot("27a-karaoke-ohne-esp");
        if (ui_music_bt() == 0) ui_set_music_bt(1);
        bt.a2dp = 1; bt_on_track("Testlied", "Band ohne Namen", "Probe", 60000); bt_on_play_state(1, 0);
        esp.seen = 1; strcpy(esp.version, "pan-1.3"); esp.last_rx_ms = now_ms; ui_tick(); shot("27b-karaoke-alte-software");
        strcpy(esp.version, "pan-1.4");
        for (k = 0; k < 8; k++) { ui.now_ms = now_ms += 500; esp.last_rx_ms = now_ms; ui_tick(); }
        if (!esp.lyr_busy) printf("KARAOKE DID NOT ASK\n");
        shot("27c-karaoke-laedt");
        for (k = 0; k < 6; k++) {
            esp_lyric_t *l = &esp_lyr[k];
            const char *t = ly[k].text;
            memset(l, 0, sizeof *l); l->ms = ly[k].ms; l->end_ms = ly[k].end; strcpy(l->text, t);
            for (w = 0; t[w]; w++) if (!w || t[w - 1] == ' ') { l->at[l->words] = (unsigned short)w; l->ms20[l->words] = (unsigned short)(l->words * 20); l->words++; }
            if (k == 3) l->words = 0;               /* one with a time for the whole line only */
        }
        esp.lyr_count = 6; esp.lyr_busy = 0; esp.lyr_kind = 2;
        {
            static const struct { int ms; const char *name; } at[] = { { 3000, "27d-karaoke-anfang" }, { 7900, "27e-karaoke-wort" }, { 16500, "27f-karaoke-lange-zeile" }, { 21000, "27g-karaoke-zeile" }, { 29000, "27h-karaoke-pause" }, { 37000, "27i-karaoke-ende" } };
            for (k = 0; k < 6; k++) {
                int f = 0;
                bt_on_play_state(1, at[k].ms); esp.last_rx_ms = now_ms;
                while (ui_frame() && f < 40) { ui_draw(); f++; }
                if (f >= 40) printf("KARAOKE NEVER RESTS\n");
                shot(at[k].name);
            }
        }
        if (!ui_wants_frames()) printf("KARAOKE DOES NOT RUN\n");
        tap(300, 150); shot("27j-karaoke-tasten");
        tap(414, 240); tap(414, 240); if (settings.lyric_ms != 400) printf("KARAOKE SHIFT %d\n", settings.lyric_ms); tap(280, 240); shot("27k-karaoke-versatz"); settings.lyric_ms = 0;
        esp.lyr_count = 0; esp.lyr_kind = 0; shot("27l-karaoke-kein-text");
        tap(448, 28); if (ui_screen() != SCREEN_MEDIA) printf("NO WAY TO THE PLAYER\n");
        shot("27m-music-bt-buttons");
        esp = keep_esp; bt.a2dp = 0; bt_on_play_state(2, 0);
    }
    tap(DOCK_HOME); if (ui_screen() == SCREEN_DASH) tap(DOCK_HOME);

    /* no phone */
    bt_on_profile(1, phone_addr, HFP_READY, now_ms);
    bt_on_disconnected();
    tap(DOCK_PHONE);
    tap(274, 27);
    shot("27-phone-none");
    grid(); tap(34, 240);
    shot("28-dashboard-no-phone");
    tap(DOCK_NAVI);                     /* navigation not running in the preview: toast */
    shot("29-toast");

    /* shell mode: the duties of the stock shell (shellsvc.c) */
    ui.now_ms = now_ms += 4000; ui_tick();   /* let the toast expire */
    shell_init(1);
    ui.car.docked = 1; ui.car.ignition_valid = 1; ui.car.ignition = 1;
    ui.car.doors_valid = 1; ui.car.doors = 1 | 32;
    shell_tick(now_ms += 500);
    shot("30-shell-doors");
    ui.car.doors = 0; ui.car.ignition = 0;
    shell_tick(now_ms += 500);
    shell_tick(now_ms += 9000);
    ui.now_ms = now_ms;
    shot("31-shell-standby");
    tap(GFX_W / 2 - 80, GFX_H / 2 + 70);  /* Anlassen */
    shell_tick(now_ms += 500);
    ui.car.ignition = 1;
    shell_tick(now_ms += 500);
    ui.pop.park = ui.pop.park_front = 1;
    { static const int f[4] = { 255, 110, 90, 255 }, r[4] = { 100, 55, 25, 70 }; memcpy(ui.pop.front, f, sizeof f); memcpy(ui.pop.rear, r, sizeof r); }
    shell_tick(now_ms += 500); shot("31b-parken-8");
    ui.pop.park_front = 0; shot("31c-parken-4");
    ui.pop.park = 0; ui.car.fuel_valid = ui.car.low_fuel = 1;
    shell_tick(now_ms += 500); shot("31d-tank");
    shell_fuel_done(); ui.car.low_fuel = 0; shell_tick(now_ms += 500);
    ui.pop.ta = 1; strcpy(ui.pop.ta_text, "Antenne"); shell_tick(now_ms += 500); shot("31e-durchsage"); ui.pop.ta = 0;
    shell_power_key(1, now_ms += 100); shell_power_key(0, now_ms += 100); shell_tick(now_ms += 300); shot("31f-uhr");
    shell_clock_off(); ui.car.docked = 0; shell_tick(now_ms += 500);
    shell_power_key(1, now_ms += 100); shell_power_key(0, now_ms += 100); shell_tick(now_ms += 300); shot("31g-taste");
    shell_standby_cancel(); ui.car.docked = 1; shell_tick(now_ms += 500);

    /* Live: the ESP32 modem (esplink.c), answers simulated */
    strcpy(settings.esp_port, "file");
    esp_init();
    ui.pos_valid = 1; ui.pos_lat = 53.0793; ui.pos_lon = 8.8017; ui.pos_ms = now_ms;
    {
        static const char *const hello[] = { "0.1", "1", "1" };
        esp_says("ESP", hello, 3);
    }
    grid();
    shot("32-home-live");
    tap(418, 180);                      /* Live tile (slot 8) */
    shot("33-live-keyboard");
    {   /* type "Rathaus" on the keyboard: R (row 0, 3) a (1, 0) t (0, 4) h (1, 5) a u (0, 6) s (1, 1) */
        static const int keys[] = { 3, 11, 4, 16, 11, 6, 12 };
        int k;
        for (k = 0; k < 7; k++) live_test_key(keys[k]);
    }
    ui.now_ms = now_ms += 1000;
    shot("34-live-typed");
    live_test_key(34);                  /* Suchen */
    {
        char id[8];
        sprintf(id, "%d", esp.find_id);
        {
            const char *a[] = { id, "1", "3", "53.07580", "8.80720", "Rathaus Bremen", "Am Markt 21, 28195 Bremen" };
            const char *b[] = { id, "2", "3", "53.16670", "8.65100", "Rathaus Vegesack", "Gerhard-Rohlfs-Stra\xC3\x9F" "e 62, 28757 Bremen" };
            const char *c[] = { id, "3", "3", "53.55000", "9.99200", "Rathaus Hamburg", "Rathausmarkt 1, 20095 Hamburg" };
            esp_says("HIT", a, 7); esp_says("HIT", b, 7); esp_says("HIT", c, 7);
        }
    }
    shot("35-live-hits");
    {
        const char *a[] = { "1", "3", "53.0300", "8.8300", "1", "18", "A1", "Stau zwischen Bremen-Arsten und Brinkum" };
        const char *b[] = { "2", "3", "53.1100", "8.7100", "2", "0", "A27", "Baustelle, rechter Fahrstreifen gesperrt" };
        const char *c[] = { "3", "3", "53.0800", "8.8200", "1", "6", "B75", "Stockender Verkehr" };
        esp_says("TRF", a, 8); esp_says("TRF", b, 8); esp_says("TRF", c, 8);
    }
    tap(349, 27);                       /* Verkehr */
    shot("36-live-traffic");
    tap(428, 27);                       /* Tanken */
    {
        char id[8];
        sprintf(id, "%d", esp.fuel_id);
        {
            const char *a[] = { id, "1", "3", "53.0810", "8.8100", "1.689", "Tankstelle Mitte", "1" };
            const char *b[] = { id, "2", "3", "53.0700", "8.8300", "1.719", "Autohof Arsten", "1" };
            const char *c[] = { id, "3", "3", "53.0900", "8.7700", "1.659", "Freie Tankstelle Walle", "0" };
            esp_says("PRICE", a, 8); esp_says("PRICE", b, 8); esp_says("PRICE", c, 8);
        }
    }
    shot("37-live-fuel");

    /* own navigation: map file from map/build_nav.py */
    voice_init("build/voice/");
    if (map_load(getenv("SHELL_MAP") ? getenv("SHELL_MAP") : "build/bremen.msm") == 0) {
        const double *xy;
        int n, k, shot_city = 0, shot_exit = 0, shot_sign = 0;
        double lat, lon;
        settings.use_navit = 0;
        ui.car.speed_valid = 0;
        ui.pos_lat = 53.0832; ui.pos_lon = 8.8136; ui.pos_ms = ++now_ms;  /* Hauptbahnhof */
        tap(DOCK_NAVI);
        ui.now_ms = now_ms; ui_tick(); ui_tick();
        shot("38-navi-map");
        {   /* places (made up, Bremen): the suggestion for 16 o'clock, the list, the lock while driving */
            void ui_test_live_edit(void);
            dr_places_parse("Oma|Am Markt 21 Bremen\nArbeit|Hauptbahnhof Bremen\nR|Weserpark||53.0590|8.9030|0,0,3,0\nR|Flughafen||53.0475|8.7867|0,1,0,0\n");
            ui.hour = 16;
            ui_tick(); shot("38c-navi-vorschlag");
            tap(170, 30); shot("37b-ziele");
            ui.car.speed_valid = 1; ui.car.speed_tenths = 500; ui_test_live_edit(); shot("37c-ziele-fahrt");
            ui.car.speed_valid = 0;
            tap(DOCK_NAVI);
        }
        route.calculating = 1; preview_calc(42); shot("38b-navi-calculating"); preview_calc(0); route.calculating = 0;
        nav_test_route(53.1700, 8.6300, "Vegesack Bahnhof");
        ui.pos_ms = ++now_ms; ui_tick(); ui_tick();
        shot("39-navi-route-3d");
        printf("  map %u ms, route %d m %d s\n", map_last_draw_ms(), route.left_m, route.left_s);
        n = route_points(&xy);
        {   /* a test speed camera (limit 50) a third of the way, warning switched on */
            FILE *f = fopen("build/test-blitzer.bin", "wb");
            int c = n / 3, la, lo; unsigned short ms = 50; short dir = -1; unsigned cnt = 1;
            map_merc_to_geo(xy[2 * c], xy[2 * c + 1], &lat, &lon);
            la = (int)(lat * 1e6); lo = (int)(lon * 1e6);
            fwrite("BLZ1", 1, 4, f); fwrite(&cnt, 4, 1, f); fwrite(&la, 4, 1, f); fwrite(&lo, 4, 1, f);
            fwrite(&ms, 2, 1, f); fwrite(&dir, 2, 1, f); fclose(f);
            cam_load("build/test-blitzer.bin");
            settings.cam_warn = 1;
        }
        for (k = 1; k < n; k++) {         /* drive along, take the interesting moments */
            map_merc_to_geo((xy[2 * k - 2] + xy[2 * k]) / 2, (xy[2 * k - 1] + xy[2 * k + 1]) / 2, &lat, &lon);
            ui.pos_lat = lat; ui.pos_lon = lon; ui.pos_ms = ++now_ms;
            ui.car.speed_valid = 1; ui.car.speed_tenths = route.motorway ? 1180 : 480;
            ui_tick(); ui_tick();
            if (k == n / 3 - 4) shot("39b-navi-blitzer");
            if (k == n / 2) {             /* hints: tight fuel, ice, cold engine */
                ui.car.docked = 1; ui.car.ignition_valid = ui.car.ignition = 1;
                ui.car.now_valid = 1; ui.car.range_km = route.left_m / 1000 + 20;
                ui.car.outside_valid = 1; ui.car.outside_tenths = 20;
                ui.car.oil_valid = 1; ui.car.oil_c = 45; ui.car.rpm_valid = 1; ui.car.rpm = 1500;
                if (pl.track_count) { pl.playing = 1; if (pl.current < 0) pl.current = 0; }
                ui_tick(); ui_tick();
                {   /* fuel-saving: 3rd gear, the car recommends the 4th, until the tip comes */
                    int i;
                    ui.car.gear_valid = 1; ui.car.gear = 3; ui.car.gear_rec = 4;
                    for (i = 0; i < 100 && dr_eco_tick(now_ms += 500, &ui.car) != DR_ECO_UPSHIFT; i++) ;
                    now_ms += 500;
                }
                shot("39c-navi-hinweise");
                ui.car.gear_valid = 0;
                ui.car.now_valid = ui.car.outside_valid = ui.car.oil_valid = 0;
                ui_tick();
            }
            if (k == n * 2 / 3) {         /* no fix for 2.7 s: on with the car's speed */
                usleep(2700000);
                ui_frame(); ui_tick();
                shot("39d-navi-tunnel");
            }
            if (!shot_city && !route.motorway && route.lane_count && route.next_m < 180 && route.next_m > 40 && k > 5) {
                shot("40-navi-lanes-city"); shot_city = 1;
                printf("  city: next %d in %d m (%s), %d lanes, map %u ms\n", route.next_type, route.next_m, route.next_street, route.lane_count, map_last_draw_ms());
            }
            if (!shot_sign && route.motorway && route.sign[0] && route.next_m > 2000) {
                shot("41-navi-motorway"); shot_sign = 1;
                printf("  motorway: next %d in %d m, exit %s, map %u ms\n", route.next_type, route.next_m, route.exit_ref, map_last_draw_ms());
            }
            if (!shot_exit && route.exit_ref[0] && route.next_m < 600) {
                shot("42-navi-exit-lanes"); shot_exit = 1;
                printf("  exit: %s %s, lanes %d, map %u ms\n", route.exit_ref, route.sign, route.lane_count, map_last_draw_ms());
            }
        }
        ui.car.speed_valid = 0;
        map_merc_to_geo(xy[2 * (n / 4)], xy[2 * (n / 4) + 1], &lat, &lon);
        for (k = 0; k < 4; k++) { ui.pos_lat = lat; ui.pos_lon = lon + k * 1e-6; ui.pos_ms = ++now_ms; ui_tick(); ui_tick(); }
        printf("  after the jump: reroutes %d, arrived %d, left %d m\n", route.reroutes, route.arrived, route.left_m);
        tap(300, 150);                  /* a tap on the map brings the buttons */
        ui_tick();
        shot("42b-navi-buttons");
        tap(GFX_W - 34, 174);           /* 2D */
        ui_tick();
        shot("43-navi-2d");
        tap(GFX_W - 34, 120); tap(GFX_W - 34, 120);   /* zoom out */
        ui_tick();
        shot("44-navi-zoomed-out");
        ui_touch_down(300, 150); ui_touch_move(260, 120); ui_touch_move(200, 100); ui_touch_up(200, 100);
        ui_tick();
        shot("45-navi-panned");
        tap(GFX_W - 34, 174);           /* back to the car */
        tap(GFX_W - 34, 174);           /* 3D again */
        ui_tick();
        tap(GFX_W - 100, 258);          /* bar: end button */
        shot("46-navi-end");
        {   /* the route menu: another way, offered with its time */
            int mx0 = 68, mw = GFX_W - 68;              /* DOCK_W in ui.c */
            tap(mx0 + mw / 2, GFX_H - 52 - 100 + 22);          /* Andere Route */
            ui_tick(); ui_toast(""); now_ms += 100; ui.now_ms = now_ms;
            shot("46b-andere-route");
            tap(mx0 + (mw - 300) / 2 + 14 + 60, 40 + 150 - 34);  /* Behalten */
            ui_tick();
            ui.car.speed_valid = 1; ui.car.speed_tenths = 480;
            tap(mx0 + 30, GFX_H - 52 - 16 - 4);                   /* the speed sign */
            ui_tick();
            shot("46c-tempo-waehlen");
            tap(mx0 + 8 + 24 + 3 * 42, GFX_H - 52 - 16 - 82 + 27);   /* 70 */
            ui_tick();
            shot("46d-tempo-gemerkt");
            tap(mx0 + 30, GFX_H - 52 - 16 - 4); tap(mx0 + 8 + 24 + 7 * 42, GFX_H - 52 - 16 - 82 + 27);   /* back to the map's value */
            ui_toast(""); ui.car.speed_valid = 0;
            ui.date_month = 12; ui.date_day = 18; ui.hour = 21; ui_tick();
            shot("46e-nacht");
            ui.hour = 16; ui_tick();
        }
        ui_siri_state(1); ui_tick();
        shot("47-siri");
        ui_siri_state(0);
    } else
        printf("  no build/bremen.msm: navigation shots skipped\n");

    {   /* the light look (Einstellungen › System › Darstellung: Immer hell) */
        void ui_test_screen(int s);
        static const int scr[5] = { SCREEN_DASH, SCREEN_MEDIA, SCREEN_PHONE, SCREEN_SETUP, SCREEN_CAR };
        settings.theme = 1;
        tap(DOCK_NAVI); ui_tick(); shot("50-hell-navi");
        ui_test_screen(scr[0]); shot("50a-hell-dashboard");
        ui_test_screen(scr[1]); shot("50b-hell-musik");
        ui_test_screen(scr[2]); shot("50c-hell-telefon");
        ui_test_screen(scr[3]); shot("50d-hell-einstellungen");
        ui_test_screen(scr[4]); shot("50e-hell-auto");
        settings.theme = 0;
    }
    write_menu_icon();
    return 0;
}
