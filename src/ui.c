/* ui - screens of the shell (v0.5), CarPlay-like, replacing the stock SEAT screens:
 *   - a dock on the left: clock, Navi / Music / Phone, Home
 *   - Dashboard: now playing with controls, car, phone at a glance
 *   - Music: own SD player (library, albums, artists, titles, queue) and Bluetooth audio
 *   - Phone: recent calls, contacts with letter index, keypad; full-screen call view
 *   - Bluetooth: connected phone, paired devices, pairing new phones
 *   - Car, Radio, Settings
 * 480x272, resistive single touch: big targets (>= 44 px), lists scroll by dragging,
 * visible feedback on touch-down. */
#include "ui.h"
#include "gfx.h"
#include "bt.h"
#include "player.h"
#include "shellsvc.h"
#include "esplink.h"
#include "espcover.h"
#include "espbt.h"
#include "map.h"
#include "platform_file.h"
#include "voice.h"
#include "touchfix.h"
#include "webradio.h"
#include "carradio.h"
#include "carpop.h"
#include "drive.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern float gfx_tracking;
extern int bt_name_swap;

/* ---------------------------------------------------------------- theme */
#define C_GROUND    0x0A0B0D
#define C_DOCK      0x050506
#define C_LINE      0x1E2024
#define C_SEP       0x23262B
#define C_CARD      0x16181C
#define C_CARD_HI   0x262A30
#define C_FIELD     0x1F2227
#define C_TRACK     0x2E3138
#define C_TEXT      0xF5F5F2
#define C_TEXT_2    0xC4C7CC
#define C_MUTED     0x8A8E96
#define C_ACCENT    0x45D4C8
#define C_ACCENT_HI 0x76E5DB
#define C_ON_ACCENT 0x062220
#define C_COVER     0x1C2A29
#define C_COVER_FG  0x6E8783
#define C_WARN      0xF2A65A
#define C_WARN_BG   0x3A2A1A
#define C_OK        0x30D158
#define C_OK_HI     0x5BE07D
#define C_RED       0xFF453A
#define C_RED_HI    0xFF6B62
#define C_SCRIM     0x000000

#define A_NAVI    0x2D7FF9
#define A_MEDIA   0xFF375F
#define A_RADIO   0xFF9F0A
#define A_KARAOKE 0xBF5AF2
#define A_PHONE   0x30D158
#define A_CAR     0x16A9C9
#define A_DEVICES 0x5E5CE6
#define A_SETUP   0x6C6F76
#define A_SEAT    0x3A3D44

#define DOCK_W 68
#define CX     (DOCK_W + 12)
#define CW     (GFX_W - CX - 12)
#define CY     12
#define CH     (GFX_H - 2 * CY)

ui_state_t ui;
settings_t settings = { 1, 0, 1, 0, "", "", 1, 0, 0, 1, 0, { 1000, 1000, 1000 }, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, { 0, 0, 0 }, 0 };   /* voice on, speed-camera warning off */   /* Navi button: own navigation (map file) by default */

static int screen = SCREEN_DASH;
static int car_page = 0;
static int lib_tab = 0;                /* 0 albums, 1 artists, 2 titles */
static int lib_artist = -1;            /* album list filtered to this artist */
static int album_open = 0;
static int phone_tab = 0;              /* 0 recent, 1 contacts, 2 keypad */
static int letters_open = 0;           /* the big letter grid instead of the contact list */
static int contact_open = 0;
static int music_bt = 1;               /* only Bluetooth music: the SD card player is gone (owner's wish, 2026-12-21) */
static int call_hidden = 0;            /* call view minimised by the driver */
static int call_auto_small;            /* this call was already shrunk to the pill once */
static int confirm_forget = -1;        /* paired device waiting for "Entfernen" confirmation */
static char dial[32];
static char toast[96];
static unsigned toast_until;

/* ---------------------------------------------------------------- hit regions */

typedef struct { int x, y, w, h, id; } region_t;
static region_t regions[96];
static int region_count;
static int pressed = 0;
static int touch_x, touch_y;

static int regions_off;                  /* ui_draw_map(): the buttons stay as the last whole picture left them */
static void region(float x, float y, float w, float h, int id)
{
    if (!regions_off && region_count < (int)(sizeof regions / sizeof regions[0])) {
        region_t *r = &regions[region_count++];
        r->x = (int)x; r->y = (int)y; r->w = (int)(w + 0.5f); r->h = (int)(h + 0.5f); r->id = id;
    }
}

/* x is only good to +-40 px at the moment (touchfix.h): the button that fits best */
static int hit_coarse(int x, int y)
{
    int k, best = 0, score = 1 << 20;
    for (k = region_count - 1; k >= 0; k--) {
        region_t *r = &regions[k];
        int slack = r->id >= 1000 ? 0 : 8, v;
        if (y < r->y - slack || y >= r->y + r->h + slack) continue;
        v = touchfix_score(x, r->x, r->w);
        if (v >= 0 && v < score) { score = v; best = r->id; }
    }
    return best;
}

/* every sample of the touch under way: x, y */
#define TOUCH_SAMPLES 48
static short tsx[TOUCH_SAMPLES], tsy[TOUCH_SAMPLES];
static int ts_n;
static void touch_sample(int x, int y) { if (ts_n < TOUCH_SAMPLES) { tsx[ts_n] = (short)x; tsy[ts_n] = (short)y; ts_n++; } }

static int hit(int x, int y);

/* Which button did the finger mean? The panel's first reading is often far off (device log 2026-12-17: first x 479,
 * the rest about 182), and in the coarse phase x jumps between grid points. Each sample votes; the first one only when
 * there is nothing else. A tap counts when 60 % agree, or the average point and 40 % agree. Else it is dropped:
 * nothing is better than the wrong button. Returns -1 for "dropped". */
static int touch_vote(int *mean_x, int *mean_y)
{
    int ids[TOUCH_SAMPLES], k, j, from = ts_n >= 3 ? 1 : 0, n = ts_n - from, best = 0, best_n = 0, mean_id, mean_n = 0;
    long sx = 0, sy = 0;
    if (n <= 0) return 0;
    for (k = from; k < ts_n; k++) { ids[k] = hit(tsx[k], tsy[k]); sx += tsx[k]; sy += tsy[k]; }
    *mean_x = (int)(sx / n); *mean_y = (int)(sy / n);
    mean_id = hit(*mean_x, *mean_y);
    for (k = from; k < ts_n; k++) {
        int c = 0;
        for (j = from; j < ts_n; j++) c += ids[j] == ids[k];
        if (c > best_n) { best_n = c; best = ids[k]; }
        if (ids[k] == mean_id) mean_n++;
    }
    if (best_n * 10 >= n * 6) return best;
    if (mean_id && mean_n * 10 >= n * 4) return mean_id;
    return -1;
}

static int hit(int x, int y)
{
    int k;
    if (touchfix_coarse()) return hit_coarse(x, y);
    for (k = region_count - 1; k >= 0; k--) {
        region_t *r = &regions[k];
        int slack = r->id >= 1000 ? 0 : 8;     /* list rows touch each other: no slack */
        if (x >= r->x - slack && x < r->x + r->w + slack && y >= r->y - slack && y < r->y + r->h + slack)
            return r->id;
    }
    return 0;
}

enum {
    ID_DOCK_NAVI = 1, ID_DOCK_MEDIA, ID_DOCK_PHONE, ID_DOCK_HOME, ID_DOCK_CALL,
    ID_TILE_NAVI = 10, ID_TILE_MEDIA, ID_TILE_PHONE, ID_TILE_RADIO,
    ID_TILE_CAR, ID_TILE_DEVICES, ID_TILE_SETUP, ID_TILE_SEAT,
    ID_CARD_MEDIA = 20, ID_CARD_CAR, ID_CARD_PHONE, ID_CARD_RECENT,
    ID_PLAY = 30, ID_NEXT, ID_PREV, ID_SHUFFLE, ID_REPEAT, ID_SEEK, ID_LIBRARY, ID_SRC_SD, ID_SRC_BT,
    ID_TAB0 = 40, ID_TAB1, ID_TAB2, ID_BACK, ID_ALBUM_PLAY, ID_ALBUM_SHUFFLE, ID_SHUFFLE_ALL,
    ID_PAGE_NOW = 50, ID_PAGE_TRIP, ID_PAGE_LOG, ID_PAGE_ECO,
    ID_ANSWER = 60, ID_REJECT, ID_HANGUP, ID_MUTE, ID_KEYS, ID_PRIVATE, ID_HIDE_CALL,
    ID_DIAL_CALL = 70, ID_DIAL_DEL, ID_OPEN_DEVICES, ID_RELOAD_PB,
    ID_DISCONNECT = 80, ID_PAIR_NEW, ID_SEARCH, ID_PAIR_OK, ID_PAIR_NO, ID_FORGET_OK, ID_FORGET_NO, ID_VISIBLE,
    ID_SET_EXIT = 90, ID_SET_DIAG, ID_SET_RECONNECT, ID_SET_NAMES, ID_SET_RESCAN, ID_SET_RESUME,
    ID_RADIO_TAB0 = 120, ID_RADIO_TAB1, ID_RADIO_FM, ID_RADIO_AM, ID_RADIO_DAB,
    ID_RADIO_PREV, ID_RADIO_NEXT, ID_RADIO_DOWN, ID_RADIO_UP, ID_WEB0 = 130, ID_WEB1, ID_WEB2, ID_WEB_PLAY,
    ID_CALL_YES = 135, ID_CALL_NO,
    ID_PARK_CLOSE = 140, ID_CLOCK_OFF, ID_FUEL_LATER, ID_FUEL_FIND, ID_TA_STOP, ID_POWER_OFF,
    ID_STANDBY_STAY = 150, ID_STANDBY_NOW,
    ID_TILE_LIVE = 155,
    ID_LIVE_TAB0 = 160, ID_LIVE_TAB1, ID_LIVE_TAB2, ID_LIVE_FIELD, ID_LIVE_MAP, ID_LIVE_CLEAR, ID_NAV_CANCEL,
    ID_FUEL0 = 170, ID_FUEL1, ID_FUEL2, ID_FUEL_REFRESH,
    ID_ESP_RECONNECT = 190, ID_ESP_RESET, ID_ESP_ONOFF,
    ID_NAV_BAR = 180, ID_NAV_END, ID_NAV_SEARCH, ID_NAV_ZOOM_IN, ID_NAV_ZOOM_OUT, ID_NAV_CENTER, ID_NAV_3D,
    ID_KB = 400,                        /* Live keyboard: ID_KB + key index */
    ID_PLACE0 = 600,                    /* places (drive.h): ID_PLACE0 + index 0..DR_PLACES-1 */
    ID_NAV_SUGGEST = 620, ID_PASSENGER, ID_NAV_FUEL, ID_NAV_PARK, ID_NAV_BREAK, ID_NAV_RESUME, ID_SIRI,
    ID_NAV_STOP, ID_NAV_ALT, ID_ALT_TAKE, ID_ALT_KEEP, ID_NAV_KEEP, ID_LIM_SIGN, ID_LIM0, ID_LIM_LAST = ID_LIM0 + 8,
    ID_KEY0 = 100,                      /* keypad: ID_KEY0 + index 0..11 */
    ID_LETTER = 200,                    /* letter index: ID_LETTER + 'A'.. */
    ID_FORGET = 300,                    /* + paired index */
    ID_PHONE_TAB0 = 340, ID_LETTERS_OPEN = 344, ID_LETTERS_PREV, ID_LETTERS_NEXT, ID_LETTERS_CLOSE,
    ID_TRIP_FUEL = 360, ID_TILE_KARAOKE = 370, ID_KAR_TAP, ID_KAR_BAR, ID_KAR_EARLY, ID_KAR_LATE,
    ID_ROW = 1000                       /* list rows: ID_ROW + index */
};

/* ---------------------------------------------------------------- state helpers */

int phone_connected(void)
{
    if (bt.available) return bt_connected();
    return ui.phone_state >= 2;
}

int phone_in_call(void)
{
    int s = ui.phone_state;
    if (bt.available) return bt_in_call();
    return s == 3 || s == 4 || s == 5 || s == 7 || s == 8 || s == 9;
}

static const char *phone_title(void)
{
    if (!phone_connected()) return "Kein Telefon";
    if (bt.available && bt.name[0]) return bt.name;
    return ui.phone_name[0] ? ui.phone_name : "Telefon";
}

static const char *phone_status(void)
{
    if (bt.available) {
        if (!bt.ready) return "Bluetooth startet";
        if (bt.hfp == HFP_CONNECTING) return "Verbindet\xE2\x80\xA6";
        if (!bt_connected()) return bt.paired_count ? "Nicht verbunden" : "Kein Telefon gekoppelt";
        if (bt_ringing()) return "Anruf kommt";
        if (bt_in_call()) return "Im Gespr\xC3\xA4" "ch";
        return bt.a2dp ? "Telefon & Musik" : "Verbunden";
    }
    if (!ui.phone_state) return "Status unbekannt";
    if (!phone_connected()) return "Nicht verbunden";
    if (ui.phone_state == 3 || ui.phone_state == 7) return "Anruf kommt";
    if (phone_in_call()) return "Im Gespr\xC3\xA4" "ch";
    return "Verbunden";
}

void ui_toast(const char *text)
{
    plat_log("toast: %s", text);
    strncpy(toast, text, sizeof toast - 1);
    toast[sizeof toast - 1] = 0;
    toast_until = ui.now_ms + 3500;
}
static void ui_toast_for(const char *text, unsigned ms) { ui_toast(text); toast_until = ui.now_ms + ms; }
/* "Hauptstr. 5, 12345 Musterstadt, Deutschland" -> "Hauptstr. 5 Musterstadt": what the map search knows */
static int goto_simplify(char *q)
{
    char out[96];
    const char *p = q;
    int changed = 0;
    out[0] = 0;
    while (*p) {
        char w[64];
        int len = 0, digits = 0, k;
        while (*p == ' ' || *p == ',') p++;
        while (*p && *p != ' ' && *p != ',') { if (len < 63) w[len++] = *p; p++; }
        w[len] = 0;
        if (!len) continue;
        for (k = 0; k < len; k++) digits += w[k] >= '0' && w[k] <= '9';
        if ((len == 5 && digits == 5) || !strcmp(w, "Deutschland") || !strcmp(w, "Germany")) { changed = 1; continue; }
        {
            size_t o = strlen(out);
            if (o + len + 2 < sizeof out) {
                if (o) out[o++] = ' ';
                memcpy(out + o, w, len + 1);
            }
        }
    }
    if (strchr(q, ',')) changed = 1;
    if (changed) { strncpy(q, out, 63); q[63] = 0; }
    return changed && out[0];
}

static const char *call_label(const bt_call_t *e)
{
    const char *n;
    if (e->name[0]) return e->name;
    n = bt_name_for(e->number);
    return n[0] ? n : e->number;
}

int ui_music_bt(void) { return music_bt; }
void ui_set_music_bt(int on) { music_bt = on; }
static int music_playing(void) { return music_bt ? bt.play_state == 1 : pl.playing; }
int ui_web_first(void) { return wr.wanted || (settings.radio_last && settings.radio_tab == 1 && !music_playing()); }

/* ---------------------------------------------------------------- icons (24-unit grid) */

enum {
    IC_NAVI = 1, IC_MUSIC, IC_PHONE, IC_RADIO, IC_CAR, IC_BT, IC_SETUP, IC_SEAT, IC_HOME,
    IC_PLAY, IC_PAUSE, IC_NEXT, IC_PREV, IC_SHUFFLE, IC_REPEAT, IC_LIST, IC_HANGUP, IC_MIC_OFF,
    IC_KEYPAD, IC_SPEAKER, IC_BACKSPACE, IC_CHEVRON_R, IC_CHEVRON_L, IC_CHEVRON_D, IC_PLUS, IC_TRASH,
    IC_CHECK, IC_PERSON, IC_CLOCK, IC_ARROW_OUT, IC_ARROW_IN, IC_ALBUM, IC_NOTE, IC_REFRESH,
    IC_SEARCH, IC_LIVE, IC_FUEL, IC_WARN, IC_SD, IC_X, IC_MIC
};

static void icon(int id, float x, float y, float s, float w)
{
    icon_begin(x, y, s, w);
    switch (id) {
    case IC_NAVI: { static const float p[] = { 4, 19.5f, 12, 3.5f, 20, 19.5f, 12, 15.5f, 4, 19.5f }; icon_polyline(p, 5); break; }
    case IC_MUSIC: case IC_NOTE: {
        static const float p[] = { 10, 18, 10, 6, 21, 4, 21, 15 };
        icon_ring(7, 18, 3); icon_ring(18, 15, 3); icon_polyline(p, 4); break;
    }
    case IC_RADIO:
        icon_rect_stroke(4, 10, 16, 10, 0); icon_line(7, 10, 18, 5); icon_ring(8, 15, 2);
        icon_line(14, 14, 17, 14); icon_line(14, 17, 17, 17); break;
    case IC_PHONE: {
        static const float p[] = { 4, 4, 8, 4, 10, 9, 7.5f, 10.5f };
        static const float q[] = { 13.5f, 16.5f, 15, 14, 20, 16, 20, 20 };
        icon_polyline(p, 4); icon_arc(17.68f, 6.32f, 11, 157.7f, 112.3f);
        icon_polyline(q, 4); icon_arc(20, 4, 16, 90, 180); break;
    }
    case IC_CAR: {
        static const float p[] = { 3, 14, 5, 8, 19, 8, 21, 14, 21, 18, 3, 18, 3, 14 };
        icon_polyline(p, 7); icon_line(6, 18, 6, 20); icon_line(18, 18, 18, 20);
        icon_fill_circle(7.5f, 14.5f, 1.9f); icon_fill_circle(16.5f, 14.5f, 1.9f); break;
    }
    case IC_BT: { static const float p[] = { 7, 7, 17, 16, 12, 20, 12, 4, 17, 8, 7, 17 }; icon_polyline(p, 6); break; }
    case IC_SD: { static const float p[] = { 6, 21, 6, 8, 11, 3, 18, 3, 18, 21, 6, 21 };
        icon_polyline(p, 6); icon_line(11, 7, 11, 9.5f); icon_line(13.5f, 6.5f, 13.5f, 9.5f); icon_line(16, 6.5f, 16, 9.5f); break; }
    case IC_X: icon_line(7, 7, 17, 17); icon_line(17, 7, 7, 17); break;
    case IC_SETUP:
        icon_ring(12, 12, 3);
        icon_line(12, 3, 12, 6); icon_line(12, 18, 12, 21); icon_line(3, 12, 6, 12); icon_line(18, 12, 21, 12);
        icon_line(5.6f, 5.6f, 7.7f, 7.7f); icon_line(16.3f, 16.3f, 18.4f, 18.4f);
        icon_line(18.4f, 5.6f, 16.3f, 7.7f); icon_line(7.7f, 16.3f, 5.6f, 18.4f); break;
    case IC_SEAT: { static const float p[] = { 14, 4, 20, 4, 20, 10 };
        icon_rect_stroke(4, 7, 13, 13, 3); icon_line(11, 13, 20, 4); icon_polyline(p, 3); break; }
    case IC_HOME:
        icon_rect_stroke(4, 4, 7, 7, 2); icon_rect_stroke(13, 4, 7, 7, 2);
        icon_rect_stroke(4, 13, 7, 7, 2); icon_rect_stroke(13, 13, 7, 7, 2); break;
    case IC_PLAY: { static const float p[] = { 7, 4, 20, 12, 7, 20 }; icon_fill_poly(p, 3); break; }
    case IC_PAUSE: icon_fill_rect(6, 4, 4.5f, 16); icon_fill_rect(13.5f, 4, 4.5f, 16); break;
    case IC_NEXT: { static const float p[] = { 4, 5, 15, 12, 4, 19 }; icon_fill_poly(p, 3); icon_fill_rect(16, 5, 3, 14); break; }
    case IC_PREV: { static const float p[] = { 20, 5, 9, 12, 20, 19 }; icon_fill_poly(p, 3); icon_fill_rect(5, 5, 3, 14); break; }
    case IC_SHUFFLE: {
        static const float a[] = { 3, 7, 7, 7, 16, 17, 20, 17 }, b[] = { 3, 17, 7, 17, 16, 7, 20, 7 };
        static const float h1[] = { 17, 4, 20, 7, 17, 10 }, h2[] = { 17, 14, 20, 17, 17, 20 };
        icon_polyline(a, 4); icon_polyline(b, 4); icon_polyline(h1, 3); icon_polyline(h2, 3); break;
    }
    case IC_REPEAT: {
        static const float a[] = { 4, 12, 4, 7, 20, 7 }, b[] = { 20, 12, 20, 17, 4, 17 };
        static const float h1[] = { 17, 4, 20, 7, 17, 10 }, h2[] = { 7, 14, 4, 17, 7, 20 };
        icon_polyline(a, 3); icon_polyline(b, 3); icon_polyline(h1, 3); icon_polyline(h2, 3); break;
    }
    case IC_LIST:
        icon_line(9, 6, 20, 6); icon_line(9, 12, 20, 12); icon_line(9, 18, 20, 18);
        icon_fill_circle(4.5f, 6, 1.4f); icon_fill_circle(4.5f, 12, 1.4f); icon_fill_circle(4.5f, 18, 1.4f); break;
    case IC_HANGUP: {
        static const float p[] = { 2, 14, 3.5f, 10.5f, 8, 8.5f, 12, 8, 16, 8.5f, 20.5f, 10.5f, 22, 14,
                                   21, 16, 17, 15, 16, 12, 8, 12, 7, 15, 3, 16 };
        icon_fill_poly(p, 13); break;
    }
    case IC_MIC:                               /* a singer's microphone, held at an angle */
        icon_ring(16, 8, 4.6f); icon_line(12.8f, 5.2f, 18.8f, 11.2f);
        icon_polyline((const float[]){ 11.6f, 9.8f, 3.6f, 18.6f, 5.4f, 20.4f, 14.2f, 12.4f }, 4); break;
    case IC_MIC_OFF:
        icon_rect_stroke(9, 3, 6, 11, 3); icon_arc(12, 11, 7, 0, 180); icon_line(12, 18, 12, 21);
        icon_line(4, 3, 20, 21); break;
    case IC_KEYPAD: {
        int r, c;
        for (r = 0; r < 4; r++) for (c = 0; c < 3; c++)
            if (r < 3 || c == 1) icon_fill_circle(6 + c * 6, 3.5f + r * 5.7f, 1.7f);
        break;
    }
    case IC_SPEAKER: {
        static const float p[] = { 3, 9, 7, 9, 12, 5, 12, 19, 7, 15, 3, 15 };
        icon_fill_poly(p, 6); icon_arc(13, 12, 4, -55, 55); icon_arc(13, 12, 8, -55, 55); break;
    }
    case IC_BACKSPACE: {
        static const float p[] = { 9, 5, 21, 5, 21, 19, 9, 19, 3, 12, 9, 5 };
        icon_polyline(p, 6); icon_line(12, 9, 17, 15); icon_line(17, 9, 12, 15); break;
    }
    case IC_CHEVRON_R: { static const float p[] = { 9, 5, 16, 12, 9, 19 }; icon_polyline(p, 3); break; }
    case IC_CHEVRON_L: { static const float p[] = { 15, 5, 8, 12, 15, 19 }; icon_polyline(p, 3); break; }
    case IC_CHEVRON_D: { static const float p[] = { 5, 9, 12, 16, 19, 9 }; icon_polyline(p, 3); break; }
    case IC_PLUS: icon_line(12, 5, 12, 19); icon_line(5, 12, 19, 12); break;
    case IC_TRASH: {
        static const float l[] = { 9, 7, 9, 4, 15, 4, 15, 7 }, b[] = { 6, 7, 7, 20, 17, 20, 18, 7 };
        icon_line(4, 7, 20, 7); icon_polyline(l, 4); icon_polyline(b, 4); break;
    }
    case IC_CHECK: { static const float p[] = { 5, 12.5f, 10, 17.5f, 19, 7 }; icon_polyline(p, 3); break; }
    case IC_PERSON: icon_ring(12, 8, 4); icon_arc(12, 22, 8, 180, 360); break;
    case IC_CLOCK: { static const float p[] = { 12, 7, 12, 12, 16, 14 }; icon_ring(12, 12, 9); icon_polyline(p, 3); break; }
    case IC_ARROW_OUT: { static const float p[] = { 10, 7, 17, 7, 17, 14 }; icon_line(7, 17, 17, 7); icon_polyline(p, 3); break; }
    case IC_ARROW_IN: { static const float p[] = { 7, 10, 7, 17, 14, 17 }; icon_line(17, 7, 7, 17); icon_polyline(p, 3); break; }
    case IC_ALBUM: icon_ring(12, 12, 9); icon_fill_circle(12, 12, 2.2f); break;
    case IC_SEARCH: icon_ring(10, 10, 6.5f); icon_line(15, 15, 21, 21); break;
    case IC_LIVE: icon_fill_circle(12, 13, 2.2f); icon_arc(12, 13, 6, -60, 60); icon_arc(12, 13, 10, -60, 60); break;
    case IC_FUEL: {
        static const float b[] = { 5, 21, 5, 5, 14, 5, 14, 21, 5, 21 }, h[] = { 14, 10, 17, 10, 18, 18, 20, 18, 20, 8, 17, 5 };
        icon_polyline(b, 5); icon_line(5, 11, 14, 11); icon_polyline(h, 6); break;
    }
    case IC_WARN: {
        static const float t[] = { 12, 3, 22, 20, 2, 20, 12, 3 };
        icon_polyline(t, 4); icon_line(12, 9, 12, 14); icon_fill_circle(12, 17, 1.2f); break;
    }
    case IC_REFRESH: { static const float h[] = { 16, 3, 20, 6, 16, 9 }; icon_arc(12, 12, 8, 0, 270); icon_polyline(h, 3); break; }
    }
}

static unsigned ikey(int kind, int a, int b, float s, float w)   /* icon cache key */
{
    unsigned k = (unsigned)kind * 0x9E3779B1u ^ (unsigned)a * 0x85EBCA77u ^ (unsigned)b * 0xC2B2AE3Du
               ^ (unsigned)(int)(s * 10 + 0.5f) * 0x27D4EB2Fu ^ (unsigned)(int)(w * 10 + 0.5f) * 0x165667B1u;
    return k ? k : 1;
}

static void icon_c(int id, float x, float y, float s, float w, color_t c)
{
    icon_key(ikey(1, id, 0, s, w));
    icon(id, x, y, s, w);
    icon_end(c);
    icon_key(0);
}

static color_t darker(color_t c) { return ((c >> 1) & 0x7F7F7F) + ((c >> 2) & 0x3F3F3F); }

static void app_icon(int ic, color_t bg, float x, float y, float size, int down)
{
    gfx_round_rect(x, y, size, size, size * 0.24f, down ? darker(bg) : bg);
    icon_c(ic, x + size * 0.22f, y + size * 0.22f, size * 0.56f, size > 50 ? 2.2f : 2.0f, 0xFFFFFF);
}

/* ---------------------------------------------------------------- text and widgets */

static float text_right(int font, float size, float right, float y, color_t c, const char *s)
{
    float w = gfx_text_width(font, size, s);
    gfx_text(font, size, right - w, y, c, s);
    return w;
}

static void text_center(int font, float size, float cx, float y, color_t c, const char *s)
{
    gfx_text(font, size, cx - gfx_text_width(font, size, s) / 2, y, c, s);
}

static void text_center_fit(int font, float size, float cx, float y, float max_w, color_t c, const char *s)
{
    float w = gfx_text_width(font, size, s);
    if (w > max_w) w = max_w;
    gfx_text_fit(font, size, cx - w / 2, y, max_w, c, s);
}

static void caps(int font, float x, float y, color_t c, const char *s, int right_aligned)
{
    gfx_tracking = 0.66f;
    if (right_aligned) text_right(font, 11, x, y, c, s);
    else gfx_text(font, 11, x, y, c, s);
    gfx_tracking = 0;
}

/* screen title, optional back chevron; returns the y where the body starts */
static float header(const char *title, int back)
{
    float x = CX;
    if (back) {
        int down = pressed == ID_BACK;
        gfx_round_rect(CX, CY, 32, 32, 16, down ? C_CARD_HI : C_CARD);
        icon_c(IC_CHEVRON_L, CX + 7, CY + 7, 18, 2.4f, C_TEXT);
        region(CX - 6, CY - 6, 44, 44, ID_BACK);
        x += 42;
    }
    gfx_text_fit(FONT_BOLD, 21, x, CY + 2, CW - (x - CX) - 150, C_TEXT, title);
    return CY + 44;
}

static void pill_button(float x, float y, float w, float h, int id, color_t bg, color_t fg, int ic, const char *text)
{
    int down = pressed == id;
    float tw = text ? gfx_text_width(FONT_SEMIBOLD, 14, text) : 0, iw = ic ? 18 : 0, gap = ic && text ? 7 : 0;
    float sx = x + (w - tw - iw - gap) / 2;
    gfx_round_rect(x, y, w, h, h / 2, down ? (bg == C_CARD ? C_CARD_HI : darker(bg)) : bg);
    if (ic) icon_c(ic, sx, y + (h - 18) / 2, 18, 2.2f, fg);
    if (text) gfx_text(FONT_SEMIBOLD, 14, sx + iw + gap, y + (h - gfx_line_height(14)) / 2, fg, text);
    region(x, y, w, h, id);
}

static void round_button(float cx, float cy, float r, int id, color_t bg, color_t fg, int ic, float ic_size)
{
    int down = pressed == id;
    if (!bg) { if (down) gfx_circle(cx, cy, r, C_CARD_HI); }
    else gfx_circle(cx, cy, r, down ? (bg == C_CARD ? C_CARD_HI : darker(bg)) : bg);
    icon_c(ic, cx - ic_size / 2, cy - ic_size / 2, ic_size, 2.2f, fg);
    region(cx - r, cy - r, 2 * r, 2 * r, id);
}

static void card(float x, float y, float w, float h, int id)
{
    gfx_round_rect(x, y, w, h, 16, pressed == id && id ? C_CARD_HI : C_CARD);
    if (id) region(x, y, w, h, id);
}

static void toggle(float x, float y, int on)
{
    gfx_round_rect(x, y, 46, 28, 14, on ? C_OK : C_TRACK);
    gfx_circle(on ? x + 32 : x + 14, y + 14, 11.5f, 0xFFFFFF);
}

/* segmented control: n labels, active index */
static void segments(float x, float y, float w, int n, const char *const *labels, int active, int first_id)
{
    float sw = (w - 4) / n;
    int k;
    gfx_round_rect(x, y, w, 30, 15, C_CARD);
    for (k = 0; k < n; k++) {
        float sx = x + 2 + k * sw;
        int down = pressed == first_id + k;
        if (k == active || down) gfx_round_rect(sx, y + 2, sw, 26, 13, k == active ? C_TRACK : C_CARD_HI);
        text_center(FONT_SEMIBOLD, 12, sx + sw / 2, y + 2 + (26 - gfx_line_height(12)) / 2, k == active ? C_TEXT : C_MUTED, labels[k]);
        region(sx, y - 6, sw, 42, first_id + k);
    }
}

static void format_mss(char *out, int seconds)
{
    if (seconds < 0) seconds = 0;
    if (seconds >= 3600) sprintf(out, "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    else sprintf(out, "%d:%02d", seconds / 60, seconds % 60);
}

static void tenths(char *out, int v)
{
    int a = v < 0 ? -v : v;
    sprintf(out, "%s%d,%d", v < 0 ? "-" : "", a / 10, a % 10);
}

/* placeholder art: coloured square with a note */
static void cover_placeholder(float x, float y, float s, color_t tint)
{
    float i = s * 0.4f > 60 ? 60 : s * 0.4f;                       /* icons are 64 px at most */
    gfx_round_rect(x, y, s, s, s * 0.1f, tint ? gfx_mix(tint, C_GROUND, 0.55f) : C_COVER);
    icon_c(IC_NOTE, x + (s - i) / 2, y + (s - i) / 2, i, s > 100 ? 1.6f : 1.8f, tint ? gfx_mix(tint, 0xFFFFFF, 0.4f) : C_COVER_FG);
}

static color_t name_color(const char *name)     /* stable colour per name, for avatars */
{
    static const color_t c[] = { 0x5E5CE6, 0x2D7FF9, 0x16A9C9, 0x30D158, 0xFF9F0A, 0xFF375F, 0xBF5AF2, 0x64D2FF };
    unsigned h = 0;
    while (*name) h = h * 31 + (unsigned char)*name++;
    return c[h % 8];
}

static void avatar(float x, float y, float s, const char *name)
{
    char ini[8] = "";
    const unsigned char *p = (const unsigned char *)name;
    int n = 0;
    gfx_circle(x + s / 2, y + s / 2, s / 2, gfx_mix(name_color(name), C_GROUND, 0.35f));
    /* first letter (whole UTF-8 sequence) of the first and the last word */
    while (*p && n < 4) {
        int len = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : 4, k;
        if (*p >= '0' && *p <= '9') break;
        for (k = 0; k < len && p[k]; k++) ini[n++] = (char)p[k];
        ini[n] = 0;
        p = (const unsigned char *)strchr((const char *)p, ' ');
        if (!p) break;
        p++;
        if (strchr((const char *)p, ' ')) p = (const unsigned char *)strrchr((const char *)p, ' ') + 1;
        if (n >= 2) { /* two letters max */ }
    }
    if (ini[0]) text_center(FONT_SEMIBOLD, s * 0.38f, x + s / 2, y + (s - gfx_line_height(s * 0.38f)) / 2, 0xFFFFFF, ini);
    else icon_c(IC_PERSON, x + s * 0.25f, y + s * 0.25f, s * 0.5f, 1.8f, 0xFFFFFF);
}

static void draw_toast(void)
{
    float w, h = 34, x, y = GFX_H - 14 - h;
    if (!toast[0]) return;
    w = gfx_text_width(FONT_MEDIUM, 13, toast) + 32;
    x = CX + (CW - w) / 2;
    gfx_round_rect(x, y, w, h, h / 2, 0x2C3036);
    text_center(FONT_MEDIUM, 13, x + w / 2, y + (h - gfx_line_height(13)) / 2, C_TEXT, toast);
}

/* ---------------------------------------------------------------- scrolling lists */

typedef struct { float scroll; int count; float row_h; float view_h; } list_t;
static list_t list_lib, list_album, list_contacts, list_recent, list_devices, list_setup, list_found, list_live, list_radio;
static list_t *drag_list;              /* list under the finger */
static int drag_y0, dragging;
static float drag_scroll0;
static struct { int x, y, w, h; list_t *l; } list_areas[3];
static int list_area_count;

static void list_clamp(list_t *l)
{
    float max = l->count * l->row_h - l->view_h;
    if (l->scroll > max) l->scroll = max;
    if (l->scroll < 0) l->scroll = 0;
}

/* starts a list: clips to the area, returns the first visible row */
static int list_begin(list_t *l, float x, float y, float w, float h, int count, float row_h)
{
    l->count = count; l->row_h = row_h; l->view_h = h;
    list_clamp(l);
    if (list_area_count < 3) {
        list_areas[list_area_count].x = (int)x; list_areas[list_area_count].y = (int)y;
        list_areas[list_area_count].w = (int)w; list_areas[list_area_count].h = (int)h;
        list_areas[list_area_count].l = l;
        list_area_count++;
    }
    gfx_clip((int)x, (int)y, (int)w, (int)h);
    return (int)(l->scroll / row_h);
}

static void list_end(list_t *l, float x, float y, float w, float h)
{
    gfx_noclip();
    /* scroll indicator */
    if (l->count * l->row_h > h + 1) {
        float total = l->count * l->row_h, bar = h * h / total;
        if (bar < 24) bar = 24;
        gfx_round_rect(x + w - 4, y + (h - bar) * (l->scroll / (total - h)), 3, bar, 1.5f, 0x4A4E56);
    }
}

/* row region clipped to the list area (rows half outside must not catch taps outside) */
static void row_region(float x, float y, float w, float h, float ly, float lh, int id)
{
    float y0 = y < ly ? ly : y, y1 = y + h > ly + lh ? ly + lh : y + h;
    if (y1 > y0) region(x, y0, w, y1 - y0, id);
}

static void separator(float x, float y, float w) { gfx_fill_rect((int)x, (int)y, (int)w, 1, C_SEP); }

/* ---------------------------------------------------------------- dock */

static int active_dock(void)
{
    switch (screen) {
    case SCREEN_MEDIA: case SCREEN_LIBRARY: case SCREEN_ALBUM: case SCREEN_KARAOKE: return settings.radio_last ? 0 : ID_DOCK_MEDIA;
    case SCREEN_RADIO: return ID_DOCK_MEDIA;                /* the radio has the music's place while it was used last */
    case SCREEN_PHONE: case SCREEN_CONTACT: return ID_DOCK_PHONE;
    case SCREEN_DASH: case SCREEN_HOME: return ID_DOCK_HOME;
    case SCREEN_LIVE: return ID_DOCK_NAVI;
    case SCREEN_NAVI: return ID_DOCK_NAVI;
    }
    return 0;
}

static int esp_online(void);
/* Bluetooth completely up: the chip's services started, the phone connected, its music channel open too.
 * That takes a while after start; before it, music from the phone makes no sound. */
static int bt_all_up(void)
{
    return bt.available && btp_stack_settled() && bt_connected() && bt.a2dp;
}
static void draw_dock(void)
{
    static const int apps[3] = { IC_NAVI, IC_MUSIC, IC_PHONE };
    static const color_t colors[3] = { A_NAVI, A_MEDIA, A_PHONE };
    static const int ids[3] = { ID_DOCK_NAVI, ID_DOCK_MEDIA, ID_DOCK_PHONE };
    const float icon_s = 44, x = (DOCK_W - icon_s) / 2;
    char clock[8];
    int k;

    if (screen != SCREEN_MEDIA && screen != SCREEN_KARAOKE) {                /* there the player's background runs through */
        gfx_fill_rect(0, 0, DOCK_W, GFX_H, C_DOCK);
        gfx_fill_rect(DOCK_W - 1, 0, 1, GFX_H, C_LINE);
    }

    sprintf(clock, "%d:%02d", ui.hour, ui.minute);
    text_center(FONT_SEMIBOLD, 15, DOCK_W / 2.0f, 9, C_TEXT, clock);

    /* status line under the clock: Bluetooth mark, or a green call pill during a hidden call */
    if (phone_in_call() && call_hidden) {
        int down = pressed == ID_DOCK_CALL;
        gfx_round_rect(10, 30, DOCK_W - 20, 18, 9, down ? C_OK_HI : C_OK);
        icon_c(IC_PHONE, DOCK_W / 2.0f - 6, 33, 12, 2.2f, 0xFFFFFF);
        region(0, 26, DOCK_W, 26, ID_DOCK_CALL);
    } else {
        icon_c(IC_BT, DOCK_W / 2.0f - 7, 31, 14, 2.0f, phone_connected() ? C_ACCENT : 0x3A3D43);
        gfx_circle(DOCK_W / 2.0f - 15, 38, 3.5f, bt_all_up() ? 0xBF5AF2 : 0x3A3D43);   /* purple: everything is up, sound works */
        if (esp_online()) gfx_circle(DOCK_W / 2.0f + 13, 38, 3, C_OK);   /* ESP32: internet through the phone */
    }

    for (k = 0; k < 3; k++) {
        float y = 56 + k * 54;
        if (k == 1 && settings.radio_last) app_icon(IC_RADIO, A_RADIO, x, y, icon_s, pressed == ids[k]);
        else app_icon(apps[k], colors[k], x, y, icon_s, pressed == ids[k]);
        if (active_dock() == ids[k])
            gfx_circle(4, y + icon_s / 2, 2.5f, C_TEXT);
        /* small playing / missed-call marks on the icons */
        if (k == 1 && (settings.radio_last ? wr.wanted || carradio_tuner() : music_playing())) gfx_circle(x + icon_s - 3, y + 3, 5, C_ACCENT);
        region(0, y - 5, DOCK_W, icon_s + 10, ids[k]);
    }
    {
        float y = GFX_H - 10 - icon_s;
        int down = pressed == ID_DOCK_HOME;
        gfx_round_rect(x, y, icon_s, icon_s, 12, down ? C_CARD_HI : C_CARD);
        icon_c(IC_HOME, x + 11, y + 11, 22, 2.0f, active_dock() == ID_DOCK_HOME ? C_TEXT : C_TEXT_2);
        region(0, y - 5, DOCK_W, icon_s + 15, ID_DOCK_HOME);
    }
}

/* ---------------------------------------------------------------- now playing data */

typedef struct {
    const char *title, *artist, *album, *source;
    int pos_s, len_s, available;
    const uint32_t *cover;
    color_t tint;
} np_t;

static np_t now_playing(void)
{
    np_t n;
    memset(&n, 0, sizeof n);
    if (music_bt) {
        n.source = "BLUETOOTH";
        n.available = bt.track_title[0] != 0;
        n.title = bt.track_title; n.artist = bt.track_artist; n.album = bt.track_album;
        n.pos_s = bt_position_ms(ui.now_ms) / 1000; n.len_s = bt.track_len_ms / 1000;
        n.cover = espcover_for(bt.track_title, &n.tint);   /* from the ESP32 (Spotify), if it matches */
        if ((!n.available || bt_silent(ui.now_ms)) && esp.now_valid && esp_connected(ui.now_ms) && esp.now_title[0]) {
            /* the phone sent no title over AVRCP, or stopped answering: take Spotify's, which the ESP32 reports ($NOW) */
            n.available = 1;
            n.title = esp.now_title; n.artist = esp.now_artist; n.album = esp.now_album;
            n.cover = espcover_for(esp.now_title, &n.tint);
        }
    } else {
        n.source = "SD-KARTE";
        if (pl.current >= 0 && pl.current < pl.track_count) {
            const pl_track_t *t = &pl.tracks[pl.current];
            n.available = 1;
            n.title = t->title; n.artist = t->artist; n.album = t->album;
            n.pos_s = pl.position_ms / 1000; n.len_s = pl.duration_ms / 1000;
            if (pl.has_cover) { n.cover = pl.cover; n.tint = pl.tint; }
        }
    }
    if (!n.title) n.title = "";
    if (!n.artist) n.artist = "";
    if (!n.album) n.album = "";
    return n;
}

static void cover_at(const np_t *n, float x, float y, float s)
{
    if (n->cover && s == PL_COVER) gfx_image((int)x, (int)y, PL_COVER, PL_COVER, n->cover, 12);
    else if (n->cover) {
        /* made small once per cover, every pixel the mean of what it covers */
        static uint32_t tmp[PL_COVER * PL_COVER];
        static uint32_t made_for;
        static int made_size;
        uint32_t mark = 2166136261u;
        int is = (int)s, i, j, k;
        for (k = 0; k < PL_COVER * PL_COVER; k += 61) mark = (mark ^ n->cover[k]) * 16777619u;
        if (mark != made_for || is != made_size) {
            made_for = mark; made_size = is;
            for (j = 0; j < is; j++) for (i = 0; i < is; i++) {
                int x0 = i * PL_COVER / is, x1 = (i + 1) * PL_COVER / is, y0 = j * PL_COVER / is, y1 = (j + 1) * PL_COVER / is, u, v, m;
                unsigned r = 0, g = 0, l = 0;
                for (v = y0; v < y1; v++) for (u = x0; u < x1; u++) {
                    uint32_t q = n->cover[v * PL_COVER + u];
                    r += q >> 16 & 255; g += q >> 8 & 255; l += q & 255;
                }
                m = (x1 - x0) * (y1 - y0);
                tmp[j * is + i] = (r / m) << 16 | (g / m) << 8 | l / m;
            }
        }
        gfx_image((int)x, (int)y, is, is, tmp, s * 0.08f);
    } else
        cover_placeholder(x, y, s, n->tint);
}

static void progress_bar(float x, float y, float w, int pos_s, int len_s, int seek_id)
{
    char a[16], b[16];
    float f = len_s > 0 ? (float)pos_s / len_s : 0;
    if (f > 1) f = 1;
    gfx_round_rect(x, y, w, 5, 2.5f, C_TRACK);
    if (f > 0) gfx_round_rect(x, y, w * f < 5 ? 5 : w * f, 5, 2.5f, C_TEXT);
    format_mss(a, pos_s);
    format_mss(b, len_s);
    gfx_text(FONT_MEDIUM, 11, x, y + 10, C_MUTED, a);
    sprintf(b + strlen(b), "%s", "");
    if (len_s > 0) {
        char rest[20];
        rest[0] = '-';
        format_mss(rest + 1, len_s - pos_s);
        text_right(FONT_MEDIUM, 11, x + w, y + 10, C_MUTED, rest);
    }
    if (seek_id) region(x, y - 14, w, 32, seek_id);
}

static void transport(float cx, float y, float big, int with_modes)
{
    float r = big / 2, gap = big * 1.15f;
    int playing = screen == SCREEN_DASH && ui_web_first() ? wr.wanted : music_playing();
    round_button(cx, y, r, ID_PLAY, C_TEXT, C_GROUND, playing ? IC_PAUSE : IC_PLAY, big * 0.42f);
    round_button(cx - gap, y, r * 0.78f, ID_PREV, 0, C_TEXT, IC_PREV, big * 0.4f);
    round_button(cx + gap, y, r * 0.78f, ID_NEXT, 0, C_TEXT, IC_NEXT, big * 0.4f);
    if (with_modes && !music_bt) {
        round_button(cx - 2 * gap, y, r * 0.7f, ID_SHUFFLE, 0, pl.shuffle ? C_ACCENT : C_MUTED, IC_SHUFFLE, big * 0.34f);
        round_button(cx + 2 * gap, y, r * 0.7f, ID_REPEAT, 0, pl.repeat ? C_ACCENT : C_MUTED, IC_REPEAT, big * 0.34f);
        if (pl.repeat == 2) {
            gfx_circle(cx + 2 * gap + big * 0.2f, y - big * 0.2f, 6.5f, C_ACCENT);
            text_center(FONT_BOLD, 9, cx + 2 * gap + big * 0.2f, y - big * 0.2f - 5.5f, C_ON_ACCENT, "1");
        }
    }
}

/* ---------------------------------------------------------------- dashboard */

static const char *web_state(void)
{
    static char b[48];
    if (!wr.wanted) return "Aus";
    if (wr.held) return "Pause f\xC3\xBCr den Anruf";
    switch (wr.state) {
    case WR_PLAYING: return "L\xC3\xA4uft live";
    case WR_BUFFERING:
        if (wr.rate >= 0 && wr.rate < 20) { sprintf(b, "Zu langsam: %d von 24 KB/s", wr.rate); return b; }
        sprintf(b, "L\xC3\xA4" "dt\xE2\x80\xA6 %d %%", webradio_percent()); return b;
    case WR_FAILED: return "Keine Verbindung";
    }
    return "Verbindet\xE2\x80\xA6";
}

#define DASH_MAP_W 206
static void dash_map(float x, float y, float w, float h);
static void dash_next(float x, float y, float w, float h);
static void dash_info(float x, float y, float w, float h);
/* CarPlay-like: the map big on the left; on the right the next step (or the favourites), the music, the weather */
static void draw_dash(void)
{
    const float lw = DASH_MAP_W, rx = CX + lw + 10, rw = CW - lw - 10, gap = 8, rh = (CH - 2 * gap) / 3;
    np_t n = now_playing();
    int web = ui_web_first();
    if (web) {
        memset(&n, 0, sizeof n);
        n.available = 1; n.tint = A_RADIO; n.album = "";
        n.source = "ENRICO OSTENDORF";
        n.title = wr.title[0] ? wr.title : wr_channels[wr.channel].name;
        n.artist = wr.title[0] ? wr.artist : wr_channels[wr.channel].line;
    }
    dash_map(CX, CY, lw, CH);
    dash_next(rx, CY, rw, rh);

    /* music: cover and the three buttons (a tap on the cover opens the player) */
    {
        float y0 = CY + rh + gap, cs = rh - 20;
        color_t base = pressed == ID_CARD_MEDIA ? C_CARD_HI : C_CARD;
        gfx_round_rect(rx, y0, rw, rh, 16, n.tint ? gfx_mix(base, n.tint, 0.22f) : base);
        cover_at(&n, rx + 10, y0 + 10, cs);
        region(rx, y0, cs + 16, rh, ID_CARD_MEDIA);
        transport(rx + 10 + cs + (rw - cs - 10) / 2, y0 + rh / 2, 30, 0);
    }
    dash_info(rx, CY + 2 * (rh + gap), rw, rh);
}

/* ---------------------------------------------------------------- app grid */

static const struct { int id, ic; color_t c; const char *label; } tiles[8] = {
    { ID_TILE_NAVI, IC_NAVI, A_NAVI, "Navi" }, { ID_TILE_MEDIA, IC_MUSIC, A_MEDIA, "Musik" },
    { ID_TILE_PHONE, IC_PHONE, A_PHONE, "Telefon" }, { ID_TILE_KARAOKE, IC_MIC, A_KARAOKE, "Karaoke" },
    { ID_TILE_CAR, IC_CAR, A_CAR, "Auto" }, { ID_TILE_DEVICES, IC_BT, A_DEVICES, "Bluetooth" },
    { ID_TILE_SETUP, IC_SETUP, A_SETUP, "Einstellungen" }, { ID_TILE_SEAT, IC_SEAT, A_SEAT, "SEAT-Men\xC3\xBC" },
};

static void draw_home(void)
{
    const float col = CW / 4.0f, icon_s = 62, row_h = 120;
    int k;
    for (k = 0; k < 8; k++) {
        float cx = CX + col * (k % 4) + col / 2, y = CY + 14 + (k / 4) * row_h;
        int id = tiles[k].id, ic = tiles[k].ic;
        color_t c = tiles[k].c;
        const char *label = tiles[k].label;
        if (id == ID_TILE_SEAT && shell.active) {   /* as the shell there is no SEAT menu: Live instead */
            id = ID_TILE_LIVE; ic = IC_LIVE; c = 0x0A84FF; label = "Suche";
        }
        app_icon(ic, c, cx - icon_s / 2, y, icon_s, pressed == id);
        text_center(FONT_MEDIUM, 12, cx, y + icon_s + 8, C_TEXT, label);
        region(cx - col / 2, y - 6, col, icon_s + 32, id);
    }
}

/* ---------------------------------------------------------------- music: now playing */

/* The cover, strongly blurred, fills the screen behind the player (as in CarPlay): shrunk to 24 x 24, smoothed, drawn
 * large and darkened. Built once per cover, then only copied. */
#define BD_W GFX_W                             /* the side bar lies on it too */
#define BD_N 24
static const uint32_t *media_backdrop(const uint32_t *cover)
{
    static uint32_t out[BD_W * GFX_H];
    static uint32_t made_for;
    static int grid[2][BD_N * BD_N][3];
    static const unsigned char bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    uint32_t mark = 2166136261u;
    int k, c, x, y, pass, side = 0;
    long light = 0;
    for (k = 0; k < PL_COVER * PL_COVER; k += 61) mark = (mark ^ cover[k]) * 16777619u;
    if (mark == made_for) return out;
    made_for = mark;
    for (y = 0; y < BD_N; y++) for (x = 0; x < BD_N; x++) {
        int x0 = x * PL_COVER / BD_N, x1 = (x + 1) * PL_COVER / BD_N, y0 = y * PL_COVER / BD_N, y1 = (y + 1) * PL_COVER / BD_N, i, j, s[3] = { 0, 0, 0 };
        for (j = y0; j < y1; j++) for (i = x0; i < x1; i++) {
            uint32_t p = cover[j * PL_COVER + i];
            s[0] += p >> 16 & 255; s[1] += p >> 8 & 255; s[2] += p & 255;
        }
        for (c = 0; c < 3; c++) grid[0][y * BD_N + x][c] = s[c] * 16 / ((x1 - x0) * (y1 - y0));
    }
    for (pass = 0; pass < 6; pass++, side ^= 1)                    /* three times across, three times down */
        for (y = 0; y < BD_N; y++) for (x = 0; x < BD_N; x++) for (c = 0; c < 3; c++) {
            int d, sum = 0;
            for (d = -2; d <= 2; d++) {
                int u = (pass & 1 ? y : x) + d;
                u = u < 0 ? 0 : u >= BD_N ? BD_N - 1 : u;
                sum += grid[side][pass & 1 ? u * BD_N + x : y * BD_N + u][c];
            }
            grid[side ^ 1][y * BD_N + x][c] = sum / 5;
        }
    for (k = 0; k < BD_N * BD_N; k++) light += grid[0][k][0] * 3 + grid[0][k][1] * 6 + grid[0][k][2];
    light /= 160 * BD_N * BD_N;                                    /* mean brightness 0..255 */
    {   /* dark enough for white text, whatever the cover: a bright one is dimmed more */
        int dim = light > 90 ? (int)(256 * 62 / light) : 176;
        for (k = 0; k < BD_N * BD_N; k++) {
            int *g = grid[0][k], l = (g[0] * 3 + g[1] * 6 + g[2]) / 10;
            for (c = 0; c < 3; c++) { int v = (l + (g[c] - l) * 3 / 2) * dim / 256; g[c] = v < 0 ? 0 : v; }   /* stronger colours */
        }
    }
    for (y = 0; y < GFX_H; y++) {
        int gy = (BD_N - 1) * 256 * (BD_W - GFX_H) / (2 * BD_W) + y * ((BD_N - 1) * 256) / BD_W, fy = gy & 255, shade = 256 - y * 70 / GFX_H;
        const int (*a)[3] = (const int (*)[3])grid[0] + (gy >> 8) * BD_N, (*b)[3] = a + BD_N;
        for (x = 0; x < BD_W; x++) {
            int gx = x * ((BD_N - 1) * 256) / BD_W, i = gx >> 8, fx = gx & 255, n = bayer[y & 3][x & 3], v[3];
            for (c = 0; c < 3; c++) {
                int t = a[i][c] * (256 - fx) + a[i + 1][c] * fx, u = b[i][c] * (256 - fx) + b[i + 1][c] * fx;
                v[c] = ((t >> 8) * (256 - fy) + (u >> 8) * fy) / 256 * shade / 256;        /* 16 times the value */
                v[c] = (v[c] + n * (c == 1 ? 4 : 8)) >> 4;       /* the screen has 5-6 bits per colour: no visible steps */
                if (v[c] > 255) v[c] = 255;
            }
            out[y * BD_W + x] = (uint32_t)v[0] << 16 | (uint32_t)v[1] << 8 | (uint32_t)v[2];
        }
    }
    return out;
}

#define DASH_S PL_COVER                        /* the cover, as tall as the screen allows with a margin */
#define DASH_X (CX + DASH_S + 16)
#define DASH_W (GFX_W - 14 - DASH_X)
#define MEDIA_BAR_Y 140
static void draw_media_raw(void);
static void draw_media(void)              /* the player keeps its look: the backdrop comes from the cover */
{
    gfx_keep(1);
    draw_media_raw();
    gfx_keep(0);
}
static void draw_media_raw(void)
{
    np_t n = now_playing();
    const float top = (GFX_H - DASH_S) / 2, x = DASH_X, w = DASH_W, mid = x + w / 2;
    float y = 58;

    if (n.cover) gfx_image(0, 0, BD_W, GFX_H, media_backdrop(n.cover), 0);
    else if (n.tint) gfx_vgradient(0, 0, GFX_W, GFX_H, gfx_mix(C_GROUND, n.tint, 0.35f), C_GROUND);
    else gfx_clear(C_GROUND);
    cover_at(&n, CX, top, DASH_S);

    /* top right: karaoke (no SD card and no radio any more: owner's wish, 2026-12-21) */
    round_button(GFX_W - 14 - 18, 28, 18, ID_TILE_KARAOKE, C_TRACK, C_TEXT, IC_MIC, 18);

    if (n.available) {
        gfx_text_fit(FONT_BOLD, 19, x, y, w, C_TEXT, n.title);
        y += gfx_line_height(19) + 2;
        gfx_text_fit(FONT_MEDIUM, 14, x, y, w, C_TEXT_2, n.artist);
        y += gfx_line_height(14) + 1;
        gfx_text_fit(FONT_REGULAR, 12, x, y, w, 0xB4B8C0, n.album);
        progress_bar(x, MEDIA_BAR_Y, w, n.pos_s, n.len_s, music_bt ? 0 : ID_SEEK);
    } else if (music_bt) {
        gfx_text_fit(FONT_BOLD, 18, x, y, w, C_TEXT, "Bluetooth-Audio");
        y += gfx_line_height(18) + 4;
        gfx_text_fit(FONT_REGULAR, 13, x, y, w, C_TEXT_2,
                     !bt.available ? "Nicht bereit" : bt.a2dp ? "Musik am Telefon starten" : "Telefon verbinden");
        if (bt.a2dp && !bt.avrcp)
            gfx_text_fit(FONT_REGULAR, 12, x, y + 22, w, C_MUTED, "Keine Titelinfos");
    } else {
        gfx_text_fit(FONT_BOLD, 18, x, y, w, C_TEXT, pl.track_count ? "Nichts ausgew\xC3\xA4hlt" : "Keine Musik");
        y += gfx_line_height(18) + 4;
        if (pl.scanning)
            gfx_text_fit(FONT_REGULAR, 13, x, y, w, C_TEXT_2, "SD-Karte wird gelesen\xE2\x80\xA6");
        else if (pl.track_count) {
            char b[48];
            sprintf(b, "%d Titel \xC2\xB7 %d Alben", pl.track_count, pl.album_count);
            gfx_text_fit(FONT_REGULAR, 13, x, y, w, C_TEXT_2, b);
            pill_button(x, y + 26, w, 38, ID_SHUFFLE_ALL, C_ACCENT, C_ON_ACCENT, IC_SHUFFLE, "Alles mischen");
        } else
            gfx_text_fit(FONT_REGULAR, 13, x, y, w, C_TEXT_2, "MP3s auf die Karte kopieren");
    }
    if (!music_bt && pl.error) gfx_text_fit(FONT_REGULAR, 11, x, 122, w, C_WARN, "Datei nicht abspielbar");
    transport(mid, music_bt ? 206 : 196, 48, 0);
    if (!music_bt) {
        round_button(mid - 44, 245, 17, ID_SHUFFLE, 0, pl.shuffle ? C_ACCENT : C_TEXT_2, IC_SHUFFLE, 18);
        round_button(mid + 44, 245, 17, ID_REPEAT, 0, pl.repeat ? C_ACCENT : C_TEXT_2, IC_REPEAT, 18);
        if (pl.repeat == 2) {
            gfx_circle(mid + 55, 235, 6.5f, C_ACCENT);
            text_center(FONT_BOLD, 9, mid + 55, 229.5f, C_ON_ACCENT, "1");
        }
    }
}

/* ---------------------------------------------------------------- karaoke: the words of the song, in time
 *
 * The text comes from the ESP32 (esp_lyrics, from lrclib.net) and is only asked for while this page is open. The line being
 * sung stands in the upper third, large and white, word by word where the times are known; the others are dimmed. */

#define KAR_FONT   23
#define KAR_ROW    29                          /* one row of text */
#define KAR_GAP    13                          /* between two lines of the song */
#define KAR_TOP    56                          /* below the head line */
#define KAR_FOCUS  101                         /* here stands the line being sung */
#define KAR_W      (GFX_W - 16 - CX)
#define KAR_ROWS   6
#define KAR_LEAD   80                          /* ms: the picture is on the screen that much later */
#define KAR_PAUSE  5000                        /* a gap longer than this shows the three dots */

static struct {
    unsigned song;                             /* checksum of the title the text belongs to, 0 = none */
    unsigned song_ms, asked_ms, progress_ms;
    int asked, seen_count, tries;
    int laid_for, laid_n;                      /* layout made for: esp.lyr_id, number of lines */
    short top[ESP_LYR_LINES + 1];              /* y of each line in the whole text */
    unsigned char rows[ESP_LYR_LINES];
    float scroll; int scroll_ok;
    int drawn_line, drawn_word, drawn_dots, drawn_sec;
    unsigned ctrl_until;
} kar;

static int kar_position(void)
{
    int p = music_bt ? bt_position_ms(ui.now_ms) : pl.playing ? pp_position_ms() : (int)pl.position_ms;
    return p + settings.lyric_ms + KAR_LEAD;
}

/* where the row that starts at `from` ends (break at a space); returns the start of the next one */
static int kar_row(const char *t, int from, int *end)
{
    char b[ESP_LYR_TEXT];
    int k = from, fits = -1;
    while (t[k]) {
        int e = k;
        while (t[e] == ' ') e++;
        while (t[e] && t[e] != ' ') e++;
        memcpy(b, t + from, e - from); b[e - from] = 0;
        if (gfx_text_width(FONT_BOLD, KAR_FONT, b) > KAR_W && fits >= 0) break;
        fits = k = e;
    }
    *end = fits < 0 ? k : fits;
    k = *end;
    while (t[k] == ' ') k++;
    return k;
}

static void kar_layout(void)                   /* only the lines that came in since the last time */
{
    int k;
    if (kar.laid_for != esp.lyr_id || kar.laid_n > esp.lyr_count) { kar.laid_for = esp.lyr_id; kar.laid_n = 0; kar.top[0] = 0; }
    for (k = kar.laid_n; k < esp.lyr_count; k++) {
        const char *t = esp_lyr[k].text;
        int at = 0, e, rows = 0;
        while (t[at] && rows < KAR_ROWS) { at = kar_row(t, at, &e); rows++; }
        kar.rows[k] = (unsigned char)rows;
        kar.top[k + 1] = (short)(kar.top[k] + (rows ? rows : 1) * KAR_ROW + KAR_GAP);
    }
    kar.laid_n = esp.lyr_count;
}

/* line (-1 before the first), word in it, and in a long pause how many of the three dots are lit (0 = no pause) */
static void kar_where(int pos, int *line, int *word, int *dots)
{
    int a = 0, b = esp.lyr_count, from, to;
    while (a < b) { int m = (a + b) / 2; if (esp_lyr[m].ms <= pos) a = m + 1; else b = m; }
    *line = a - 1; *word = -1; *dots = 0;
    if (*line >= 0) {
        const esp_lyric_t *l = &esp_lyr[*line];
        int w = 0;
        while (w < l->words && l->ms + l->ms20[w] * 20 <= pos) w++;
        *word = w - 1;
    }
    if (a >= esp.lyr_count) return;
    if (*line < 0) from = 0;
    else if (!esp_lyr[*line].text[0]) from = esp_lyr[*line].ms;
    else return;
    to = esp_lyr[a].ms;
    if (to - from >= KAR_PAUSE || *line >= 0) {
        *dots = to > from ? 1 + (pos - from) * 3 / (to - from) : 1;
        if (*dots < 1) *dots = 1;
        if (*dots > 3) *dots = 3;
    }
}

static float kar_target(int line) { return line < 0 ? 0 : kar.top[line]; }

static void kar_dots(float x, float y, int lit)
{
    int k;
    for (k = 0; k < 3; k++) gfx_circle(x + 7 + k * 21, y + KAR_ROW / 2.0f, k < lit ? 6.5f : 5, k < lit ? 0xFFFFFF : 0x7C808A);
}

static void kar_line(int k, float y, int line, int word)
{
    const esp_lyric_t *l = &esp_lyr[k];
    int d = k - line, at = 0, e, r;
    color_t dim = d < 0 ? 0x70747D : d <= 1 ? 0xA2A6AF : d == 2 ? 0x888C95 : 0x70747D;
    for (r = 0; r < kar.rows[k]; r++, y += KAR_ROW) {
        int next = kar_row(l->text, at, &e);
        char b[ESP_LYR_TEXT];
        if (y > KAR_TOP - KAR_ROW && y < GFX_H) {
            if (d || !l->words) {
                memcpy(b, l->text + at, e - at); b[e - at] = 0;
                gfx_text_fit(FONT_BOLD, KAR_FONT, CX, y, KAR_W, d ? dim : 0xFFFFFF, b);
            } else {                            /* sung so far: white; to come: dimmed */
                int cut = word + 1 >= l->words ? e : l->at[word + 1];
                float x = CX;
                if (cut < at) cut = at;
                if (cut > e) cut = e;
                memcpy(b, l->text + at, cut - at); b[cut - at] = 0;
                if (b[0]) { gfx_text(FONT_BOLD, KAR_FONT, x, y, 0xFFFFFF, b); x += gfx_text_width(FONT_BOLD, KAR_FONT, b); }
                memcpy(b, l->text + cut, e - cut); b[e - cut] = 0;
                if (b[0]) gfx_text_fit(FONT_BOLD, KAR_FONT, x, y, GFX_W - x, 0xA2A6AF, b);
            }
        }
        at = next;
    }
}

static int kar_firmware_old(void)
{
    int major = 0, minor = 0;
    return esp.version[0] && sscanf(esp.version, "pan-%d.%d", &major, &minor) == 2 && major * 100 + minor < 104;
}

static void draw_karaoke_raw(void)
{
    np_t n = now_playing();
    int pos = kar_position(), line, word, dots, k, controls = (int)(kar.ctrl_until - ui.now_ms) > 0;
    const char *big = NULL, *small_ = "";

    if (n.cover) gfx_image(0, 0, BD_W, GFX_H, media_backdrop(n.cover), 0);
    else gfx_vgradient(0, 0, GFX_W, GFX_H, gfx_mix(C_GROUND, n.tint ? n.tint : A_KARAOKE, 0.35f), C_GROUND);

    region(CX, 0, GFX_W - CX, GFX_H, ID_KAR_TAP);
    if (n.available) {
        cover_at(&n, CX, 10, 36);
        gfx_text_fit(FONT_SEMIBOLD, 14, CX + 46, 11, GFX_W - CX - 46 - 112, C_TEXT, n.title);
        gfx_text_fit(FONT_REGULAR, 12, CX + 46, 30, GFX_W - CX - 46 - 112, C_TEXT_2, n.artist);
    } else gfx_text(FONT_BOLD, 18, CX, 17, C_TEXT, "Karaoke");
    round_button(GFX_W - 32, 28, 18, ID_TILE_MEDIA, C_TRACK, C_TEXT, IC_MUSIC, 18);
    round_button(GFX_W - 76, 28, 18, ID_PLAY, C_TRACK, C_TEXT, music_playing() ? IC_PAUSE : IC_PLAY, 18);

    kar_layout();
    if (!n.available) { big = "Kein Lied"; small_ = music_bt ? "Musik am Telefon starten" : "Musik starten"; }
    else if (esp.lyr_count && kar.asked) {
        kar_where(pos, &line, &word, &dots);
        kar.drawn_line = line; kar.drawn_word = word; kar.drawn_dots = dots;
        if (!kar.scroll_ok) { kar.scroll = kar_target(line); kar.scroll_ok = 1; }
        gfx_clip(CX, KAR_TOP, GFX_W - CX, GFX_H - KAR_TOP);
        if (line < 0 && dots) kar_dots(CX, KAR_FOCUS - KAR_ROW - 6, dots);
        for (k = 0; k < esp.lyr_count; k++) {
            float y = KAR_FOCUS + kar.top[k] - kar.scroll;
            if (y > GFX_H) break;
            if (KAR_FOCUS + kar.top[k + 1] - kar.scroll < KAR_TOP) continue;
            if (!esp_lyr[k].text[0]) { if (k == line) kar_dots(CX, y, dots); }
            else kar_line(k, y, line, word);
        }
        gfx_noclip();
    } else if (!esp_connected(ui.now_ms)) { big = "ESP32 nicht verbunden"; small_ = "Der Liedtext kommt aus dem Internet"; }
    else if (kar_firmware_old()) { big = "ESP32-Software zu alt"; small_ = "F\xC3\xBCr Liedtexte ist pan-1.4 n\xC3\xB6tig"; }
    else if (!kar.asked || esp.lyr_busy) { big = "Liedtext wird geladen\xE2\x80\xA6"; }
    else if (esp.lyr_kind == 3) { big = "Ohne Gesang"; small_ = "Dieses Lied ist instrumental"; }
    else if (esp.lyr_kind < 0) { big = "Gerade keine Antwort"; small_ = "Hotspot an? Es wird gleich noch einmal versucht"; }
    else { big = "Kein Liedtext gefunden"; small_ = "F\xC3\xBCr dieses Lied gibt es keinen mit Zeiten"; }
    if (big) {
        text_center_fit(FONT_BOLD, 20, CX + KAR_W / 2, 124, KAR_W, C_TEXT, big);
        text_center_fit(FONT_REGULAR, 13, CX + KAR_W / 2, 154, KAR_W, C_TEXT_2, small_);
    }
    if (controls) {                            /* after a tap: song before / next, and the text earlier / later */
        float y = GFX_H - 32;
        char b[24];
        gfx_round_rect(CX - 4, y - 24, KAR_W + 8, 48, 24, 0x1B1D22);
        region(CX - 4, y - 24, KAR_W + 8, 48, ID_KAR_BAR);
        round_button(CX + 24, y, 20, ID_PREV, 0, C_TEXT, IC_PREV, 20);
        round_button(CX + 70, y, 20, ID_NEXT, 0, C_TEXT, IC_NEXT, 20);
        gfx_text(FONT_MEDIUM, 13, CX + 128, y - gfx_line_height(13) / 2, C_TEXT_2, "Text");
        pill_button(CX + 168, y - 17, 64, 34, ID_KAR_LATE, C_TRACK, C_TEXT, 0, "sp\xC3\xA4ter");
        k = settings.lyric_ms < 0 ? -settings.lyric_ms : settings.lyric_ms;
        sprintf(b, "%s%d,%d s", settings.lyric_ms < 0 ? "\xE2\x88\x92" : settings.lyric_ms ? "+" : "", k / 1000, k / 100 % 10);
        text_center(FONT_SEMIBOLD, 13, CX + 267, y - gfx_line_height(13) / 2, C_TEXT, b);
        pill_button(CX + 302, y - 17, 64, 34, ID_KAR_EARLY, C_TRACK, C_TEXT, 0, "fr\xC3\xBCher");
    }
}
static void draw_karaoke(void) { gfx_keep(1); draw_karaoke_raw(); gfx_keep(0); }

static int kar_wants_frames(void)
{
    return screen == SCREEN_KARAOKE && kar.asked && esp.lyr_count && !shell.standby_running && (music_playing() || kar.scroll != kar_target(kar.drawn_line));
}

/* up to ten times a second: 1 = another word or line, or the text is still moving */
static int kar_frame(void)
{
    int line, word, dots, did;
    float to;
    if (screen != SCREEN_KARAOKE || !kar.asked || !esp.lyr_count) return 0;
    kar_layout();
    kar_where(kar_position(), &line, &word, &dots);
    did = line != kar.drawn_line || word != kar.drawn_word || dots != kar.drawn_dots;
    to = kar_target(line);
    if (kar.scroll != to) {
        float d = to - kar.scroll;
        if (d > 300 || d < -300) kar.scroll = to;             /* a jump in the song */
        else { kar.scroll += d * 0.45f; if (fabs(to - kar.scroll) < 1.5) kar.scroll = to; }
        did = 1;
    }
    return did;
}

/* twice a second: asks for the text of the song that plays, once per song; again after a failure */
static int kar_tick(void)
{
    np_t n;
    unsigned mark = 2166136261u;
    const char *p;
    int len, did = 0;
    if (screen != SCREEN_KARAOKE) return 0;
    n = now_playing();
    if (!n.available || !n.title[0]) { did = kar.song != 0; kar.song = 0; kar.asked = 0; return did; }
    for (p = n.title; *p; p++) mark = (mark ^ (unsigned char)*p) * 16777619u;
    for (p = n.artist; *p; p++) mark = (mark ^ (unsigned char)*p) * 16777619u;
    if (!mark) mark = 1;
    if (mark != kar.song) {
        kar.song = mark; kar.song_ms = ui.now_ms; kar.asked = 0; kar.tries = 0; kar.scroll_ok = 0;
        did = 1;
    }
    if (kar.asked && esp.lyr_busy) {                          /* on its way; nothing more for 45 s: lost */
        if (esp.lyr_count != kar.seen_count) { kar.seen_count = esp.lyr_count; kar.progress_ms = ui.now_ms; }
        if (ui.now_ms - kar.progress_ms > 45000) { esp.lyr_busy = 0; if (!esp.lyr_count) esp.lyr_kind = -1; did = 1; }
    }
    if (kar.asked && !esp.lyr_busy && !esp.lyr_count && esp.lyr_kind < 0 && kar.tries < 4 && ui.now_ms - kar.asked_ms > 60000u * kar.tries) kar.asked = 0;
    if (!kar.asked && esp_connected(ui.now_ms) && !kar_firmware_old()) {
        /* the length arrives a moment after the title: it finds the right version of the song */
        len = music_bt ? bt.track_len_ms / 1000 : (int)pl.duration_ms / 1000;
        if (ui.now_ms - kar.song_ms > (len > 0 ? 700u : 2500u)) {
            esp_lyrics(n.artist, n.title, len);
            kar.asked = 1; kar.tries++; kar.asked_ms = kar.progress_ms = ui.now_ms; kar.seen_count = 0; kar.scroll_ok = 0;
            did = 1;
        }
    }
    {   /* the bar with the buttons goes away by itself */
        static int had;
        int on = (int)(kar.ctrl_until - ui.now_ms) > 0;
        if (on != had) { had = on; did = 1; }
    }
    return did | (music_playing() ? 0 : kar_frame());
}

/* ---------------------------------------------------------------- music: library */

static int artist_album(int artist, int nth)   /* nth album of an artist, -1 none */
{
    int k;
    for (k = 0; k < pl.album_count; k++)
        if (!strcmp(pl.albums[k].artist, pl.artists[artist].name) && nth-- == 0) return k;
    return -1;
}

static void thumb(int track, float x, float y, float s, const char *name)
{
    const uint32_t *px = track >= 0 ? player_thumb(track) : NULL;
    if (px) gfx_image((int)x, (int)y, PL_THUMB, PL_THUMB, px, 8);
    else {
        gfx_round_rect(x, y, s, s, 8, gfx_mix(name_color(name), C_GROUND, 0.6f));
        icon_c(IC_NOTE, x + s * 0.28f, y + s * 0.28f, s * 0.44f, 1.8f, gfx_mix(name_color(name), 0xFFFFFF, 0.3f));
    }
}

static void draw_library(void)
{
    static const char *const tabs[3] = { "Alben", "Interpreten", "Titel" };
    float top, lx = CX, lw = CW, ly, lh, rh = 56;
    int count, first, k;
    char buf[96];

    if (lib_artist >= 0 && lib_tab == 0) {
        top = header(pl.artists[lib_artist].name, 1);
        count = pl.artists[lib_artist].albums;
    } else {
        top = header("", 1);
        segments(CX + 44, CY + 1, CW - 44, 3, tabs, lib_tab, ID_TAB0);
        count = lib_tab == 0 ? pl.album_count : lib_tab == 1 ? pl.artist_count : pl.track_count;
    }
    ly = top; lh = GFX_H - top;
    if (!count) {
        text_center(FONT_REGULAR, 14, CX + CW / 2, top + 60, C_MUTED,
                    pl.scanning ? "SD-Karte wird gelesen\xE2\x80\xA6" : "Keine MP3-Dateien gefunden.");
        return;
    }
    first = list_begin(&list_lib, lx, ly, lw, lh, count, rh);
    for (k = first; k < count && k * rh - list_lib.scroll < lh; k++) {
        float y = ly + k * rh - list_lib.scroll;
        int id = ID_ROW + k;
        if (pressed == id) gfx_round_rect(lx, y + 2, lw, rh - 4, 10, C_CARD_HI);
        if (lib_tab == 0) {
            int a = lib_artist >= 0 ? artist_album(lib_artist, k) : k;
            const pl_album_t *al = a >= 0 ? &pl.albums[a] : NULL;
            if (!al) continue;
            thumb(al->cover_track, lx + 6, y + 6, PL_THUMB, al->name);
            gfx_text_fit(FONT_SEMIBOLD, 15, lx + 62, y + 9, lw - 100, C_TEXT, al->name);
            sprintf(buf, "%s \xC2\xB7 %d Titel", al->artist, al->count);
            gfx_text_fit(FONT_REGULAR, 12, lx + 62, y + 30, lw - 100, C_MUTED, buf);
        } else if (lib_tab == 1) {
            const pl_artist_t *ar = &pl.artists[k];
            avatar(lx + 6, y + 6, PL_THUMB, ar->name);
            gfx_text_fit(FONT_SEMIBOLD, 15, lx + 62, y + 9, lw - 100, C_TEXT, ar->name);
            sprintf(buf, "%d %s \xC2\xB7 %d Titel", ar->albums, ar->albums == 1 ? "Album" : "Alben", ar->tracks);
            gfx_text_fit(FONT_REGULAR, 12, lx + 62, y + 30, lw - 100, C_MUTED, buf);
        } else {
            int t = pl.by_title[k];
            thumb(t, lx + 6, y + 6, PL_THUMB, pl.tracks[t].album);
            gfx_text_fit(FONT_SEMIBOLD, 15, lx + 62, y + 9, lw - 100, t == pl.current ? C_ACCENT : C_TEXT, pl.tracks[t].title);
            gfx_text_fit(FONT_REGULAR, 12, lx + 62, y + 30, lw - 100, C_MUTED, player_track_line2(t));
        }
        icon_c(IC_CHEVRON_R, lx + lw - 30, y + rh / 2 - 8, 16, 2.0f, 0x4A4E56);
        if (k + 1 < count) separator(lx + 62, y + rh - 1, lw - 62);
        row_region(lx, y, lw, rh, ly, lh, id);
    }
    list_end(&list_lib, lx, ly, lw, lh);
}

static void draw_album(void)
{
    const pl_album_t *al;
    float top, ly, lh, rh = 44, hx = CX, s = 96;
    int first, k;
    char buf[64];
    if (album_open < 0 || album_open >= pl.album_count) { screen = SCREEN_LIBRARY; return; }
    al = &pl.albums[album_open];
    top = header("", 1);

    /* left column: cover, name, buttons; right: tracks */
    {
        static uint32_t big[96 * 96];
        static int loaded = -1, ok;
        if (loaded != album_open) { ok = !player_cover(al->cover_track, 96, big); loaded = album_open; }
        if (ok) gfx_image((int)hx, CY + 44, 96, 96, big, 10);
        else cover_placeholder(hx, CY + 44, s, name_color(al->name));
    }
    gfx_text_fit(FONT_BOLD, 16, CX + 42, CY + 7, 130, C_TEXT, al->name);
    gfx_text_fit(FONT_REGULAR, 12, hx, CY + 44 + s + 6, s + 40, C_MUTED, al->artist);
    sprintf(buf, "%d Titel", al->count);
    gfx_text_fit(FONT_REGULAR, 12, hx, CY + 44 + s + 22, s + 40, C_MUTED, buf);
    pill_button(hx, GFX_H - 12 - 36, 64, 36, ID_ALBUM_PLAY, C_ACCENT, C_ON_ACCENT, IC_PLAY, NULL);
    pill_button(hx + 70, GFX_H - 12 - 36, 64, 36, ID_ALBUM_SHUFFLE, C_CARD, C_TEXT, IC_SHUFFLE, NULL);

    {
        float lx = CX + 150, lw = CW - 150;
        ly = CY; lh = GFX_H - CY;
        (void)top;
        first = list_begin(&list_album, lx, ly, lw, lh, al->count, rh);
        for (k = first; k < al->count && k * rh - list_album.scroll < lh; k++) {
            float y = ly + k * rh - list_album.scroll;
            int t = pl.by_album[al->first + k], id = ID_ROW + k, now = t == pl.current;
            if (pressed == id) gfx_round_rect(lx, y + 2, lw, rh - 4, 10, C_CARD_HI);
            if (now) icon_c(music_playing() ? IC_MUSIC : IC_PAUSE, lx + 6, y + rh / 2 - 8, 16, 1.8f, C_ACCENT);
            else {
                sprintf(buf, "%d", pl.tracks[t].track ? pl.tracks[t].track : k + 1);
                text_center(FONT_MEDIUM, 13, lx + 14, y + (rh - gfx_line_height(13)) / 2, C_MUTED, buf);
            }
            gfx_text_fit(FONT_MEDIUM, 15, lx + 34, y + (rh - gfx_line_height(15)) / 2, lw - 44, now ? C_ACCENT : C_TEXT, pl.tracks[t].title);
            if (k + 1 < al->count) separator(lx + 34, y + rh - 1, lw - 34);
            row_region(lx, y, lw, rh, ly, lh, id);
        }
        list_end(&list_album, lx, ly, lw, lh);
    }
}

/* ---------------------------------------------------------------- phone */

static void ask_dial(const char *name, const char *number);
static void copy_str(char *to, size_t size, const char *from);

static const int phone_tabs[3] = { 0, 1, 2 };          /* left to right: which phone_tab */
static void phone_header(void)
{
    static const char *const tabs[3] = { "Anrufe", "Kontakte", "Tastatur" };
    int k, on = 0;
    for (k = 0; k < 3; k++) if (phone_tabs[k] == phone_tab) on = k;
    segments(CX, CY, CW, 3, tabs, on, ID_PHONE_TAB0);
}

static void draw_not_connected(float top)
{
    float mid = top + (GFX_H - top) / 2 - 46;
    icon_c(IC_PHONE, CX + CW / 2 - 18, mid - 46, 36, 1.8f, C_MUTED);
    text_center(FONT_BOLD, 19, CX + CW / 2, mid, C_TEXT, bt.available && !bt.ready ? "Bluetooth startet" : "Kein Telefon verbunden");
    text_center(FONT_REGULAR, 13, CX + CW / 2, mid + 28, C_MUTED,
                bt.paired_count ? "Bluetooth am Telefon einschalten: es verbindet sich selbst." : "Telefon einmalig koppeln, dann verbindet es sich selbst.");
    pill_button(CX + CW / 2 - 100, mid + 56, 200, 42, ID_OPEN_DEVICES, C_CARD, C_TEXT, IC_BT, bt.paired_count ? "Verbinden" : "Telefon koppeln");
}

static void draw_recent(float top)
{
    float lx = CX, lw = CW, ly = top, lh = GFX_H - top, rh = 52;
    int first, k;
    if (!bt.log_count) {
        text_center(FONT_REGULAR, 14, CX + CW / 2, top + 70, C_MUTED,
                    bt.log_state == 1 ? "Anrufliste wird geladen\xE2\x80\xA6" : "Keine Anrufe.");
        return;
    }
    first = list_begin(&list_recent, lx, ly, lw, lh, bt.log_count, rh);
    for (k = first; k < bt.log_count && k * rh - list_recent.scroll < lh; k++) {
        const bt_call_t *e = &bt.log[k];
        float y = ly + k * rh - list_recent.scroll;
        int id = ID_ROW + k;
        color_t name_c = e->type == CALL_MISSED ? C_RED : C_TEXT;
        if (pressed == id) gfx_round_rect(lx, y + 2, lw, rh - 4, 10, C_CARD_HI);
        icon_c(e->type == CALL_OUT ? IC_ARROW_OUT : IC_ARROW_IN, lx + 8, y + rh / 2 - 8, 16, 2.0f,
               e->type == CALL_MISSED ? C_RED : C_MUTED);
        gfx_text_fit(FONT_SEMIBOLD, 15, lx + 34, y + 8, lw - 150, name_c, call_label(e));
        gfx_text_fit(FONT_REGULAR, 12, lx + 34, y + 29, lw - 150, C_MUTED,
                     e->type == CALL_MISSED ? "Verpasst" : e->type == CALL_OUT ? "Ausgehend" : "Eingehend");
        text_right(FONT_REGULAR, 12, lx + lw - 46, y + (rh - gfx_line_height(12)) / 2, C_MUTED, e->when);
        gfx_circle(lx + lw - 20, y + rh / 2, 15, gfx_mix(C_OK, C_GROUND, 0.75f));
        icon_c(IC_PHONE, lx + lw - 27, y + rh / 2 - 7, 14, 2.0f, C_OK);
        if (k + 1 < bt.log_count) separator(lx + 34, y + rh - 1, lw - 34);
        row_region(lx, y, lw, rh, ly, lh, id);
    }
    list_end(&list_recent, lx, ly, lw, lh);
}

/* contacts on their way: a bar (exact when the stack told the count, else a moving segment) and
 * what is happening in words; drawn big on the empty list, small above a list that grows */
static void contacts_progress(float x, float y, float w, int big)
{
    unsigned secs = (ui.now_ms - bt.pb_since_ms) / 1000;
    float bar_y = y + (big ? 30 : 18), frac = -1;
    char line[96];
    if (bt.pb_total > 0) frac = (float)bt.pb_rows / (float)bt.pb_total;
    if (frac > 1) frac = 1;
    if (big) text_center(FONT_SEMIBOLD, 16, x + w / 2, y, C_TEXT,
                         bt.pb_downloading ? "Kontakte kommen vom iPhone \xE2\x80\xA6" : "Kontakte werden gelesen \xE2\x80\xA6");
    gfx_round_rect(x, bar_y, w, 6, 3, C_TRACK);
    if (frac >= 0) {
        if (frac > 0.01f) gfx_round_rect(x, bar_y, w * frac, 6, 3, C_ACCENT);
    } else {                            /* unknown amount: a segment walking along, one step a second */
        float seg = w * 0.25f, pos = (float)(secs % 8) / 7.0f * (w - seg);
        gfx_round_rect(x + pos, bar_y, seg, 6, 3, C_ACCENT);
    }
    if (bt.pb_total > 0) snprintf(line, sizeof line, "%d von %d \xC2\xB7 seit %u s", bt.pb_rows, bt.pb_total, secs);
    else if (bt.contact_count) snprintf(line, sizeof line, "%d Kontakte \xC2\xB7 seit %u s", bt.contact_count, secs);
    else snprintf(line, sizeof line, bt.pb_downloading ? "Warte auf das iPhone \xC2\xB7 seit %u s" : "seit %u s", secs);
    if (big) {
        text_center(FONT_REGULAR, 13, x + w / 2, bar_y + 16, C_TEXT_2, line);
        if (bt.pb_downloading)
            text_center_fit(FONT_REGULAR, 12, x + w / 2, bar_y + 38, w, C_MUTED,
                            secs > 20 ? "Am iPhone eine Freigabe-Frage? \"Erlauben\" tippen." : "Das erste Mal dauert es bis zu 2 Minuten.");
    } else
        text_right(FONT_REGULAR, 11, x + w, y, C_MUTED, line);
}

static const char letters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ#";
static int letter_of(int row) { char c = bt.contacts[row].sort[0]; return c >= 'A' && c <= 'Z' ? c : '#'; }
static int letter_used(int c)
{
    int k;
    for (k = 0; k < bt.contact_count; k++) if (letter_of(k) == c) return 1;
    return 0;
}
static int letter_row(void)                 /* the contact at the top of the list */
{
    int k = list_contacts.row_h > 0 ? (int)((list_contacts.scroll + 1) / list_contacts.row_h) : 0;
    return k < 0 ? 0 : k >= bt.contact_count ? bt.contact_count - 1 : k;
}
static char letter_here(void) { return bt.contact_count ? (char)letter_of(letter_row()) : 'A'; }
static void letter_show(int row)
{
    list_contacts.scroll = row * list_contacts.row_h;
    list_clamp(&list_contacts);
}
/* to the first name of the next letter; back: first to the start of this one, then of the one before */
static void letter_step(int dir)
{
    int k = letter_row(), c;
    if (!bt.contact_count) return;
    c = letter_of(k);
    if (dir > 0) {
        while (k < bt.contact_count - 1 && letter_of(k) == c) k++;
    } else {
        if (k > 0 && letter_of(k - 1) != c) c = letter_of(--k);
        while (k > 0 && letter_of(k - 1) == c) k--;
    }
    letter_show(k);
}
static void icon_begin_chevron(float x, float y, int up)
{
    icon_begin(x, y, 24, 2.4f);
    if (up) { icon_line(5, 15, 12, 8); icon_line(12, 8, 19, 15); }
    else { icon_line(5, 9, 12, 16); icon_line(12, 16, 19, 9); }
    icon_end(C_TEXT);
}
/* all letters as big keys; the ones without a name are grey */
static void draw_letters(float top)
{
    const int cols = 6;
    float kw = CW / (float)cols, kh = (GFX_H - 4 - top) / 5;
    int k;
    for (k = 0; k < 27; k++) {
        char t[2] = { letters[k], 0 };
        float x = CX + (k % cols) * kw, y = top + (k / cols) * kh;
        int used = letter_used(letters[k]), id = ID_LETTER + letters[k];
        gfx_round_rect(x + 2, y + 2, kw - 4, kh - 4, 11, pressed == id ? C_ACCENT : used ? C_CARD_HI : C_CARD);
        text_center(FONT_BOLD, 20, x + kw / 2, y + (kh - gfx_line_height(20)) / 2, used ? C_TEXT : C_MUTED, t);
        if (used) region(x, y, kw, kh, id);
    }
    pill_button(CX + 3 * kw + 2, top + 4 * kh + 2, 3 * kw - 4, kh - 4, ID_LETTERS_CLOSE, C_CARD, C_TEXT, 0, "Zur\xC3\xBC" "ck");
}

static void draw_contacts(float top)
{
    float lx = CX, lw = CW - 62, ly = top, lh = GFX_H - top, rh = 48;
    int first, k;
    char prev = 0;
    if (!bt.contact_count && bt.pb_state == 1) {
        contacts_progress(CX + 40, top + 30, CW - 80, 1);
        pill_button(CX + CW / 2 - 90, top + 140, 180, 38, ID_RELOAD_PB, C_CARD, C_TEXT, IC_REFRESH, "Neu laden");
        return;
    }
    if (bt.pb_state == 1) {             /* still coming: a thin bar above the list */
        contacts_progress(lx + 6, ly, lw - 12, 0);
        ly += 28; lh -= 28;
    }
    if (!bt.contact_count) {
        const char *msg = bt.pb_state == 3 ? "Telefonbuch kam nicht an." : "Keine Kontakte.";
        text_center(FONT_REGULAR, 14, CX + CW / 2, top + 50, C_MUTED, msg);
        {
            text_center(FONT_REGULAR, 12, CX + CW / 2, top + 74, C_MUTED,
                        "iPhone: Einstellungen > Bluetooth > (i) > Kontakte synchronisieren.");
            pill_button(CX + CW / 2 - 90, top + 104, 180, 40, ID_RELOAD_PB, C_CARD, C_TEXT, IC_REFRESH, "Neu laden");
        }
        return;
    }
    if (letters_open) { draw_letters(top); return; }
    first = list_begin(&list_contacts, lx, ly, lw, lh, bt.contact_count, rh);
    if (first > 0) prev = bt.contacts[first - 1].sort[0];
    for (k = first; k < bt.contact_count && k * rh - list_contacts.scroll < lh; k++) {
        const bt_contact_t *c = &bt.contacts[k];
        float y = ly + k * rh - list_contacts.scroll;
        int id = ID_ROW + k;
        char sub[96];
        if (pressed == id) gfx_round_rect(lx, y + 2, lw, rh - 4, 10, C_CARD_HI);
        avatar(lx + 6, y + 7, 34, c->name);
        gfx_text_fit(FONT_SEMIBOLD, 15, lx + 52, y + 6, lw - 60, C_TEXT, c->name);
        if (c->count == 1) snprintf(sub, sizeof sub, "%s%s%s", c->type[0], c->type[0][0] ? " \xC2\xB7 " : "", c->number[0]);
        else snprintf(sub, sizeof sub, "%d Nummern", c->count);
        gfx_text_fit(FONT_REGULAR, 12, lx + 52, y + 26, lw - 60, C_MUTED, sub);
        if (k + 1 < bt.contact_count) separator(lx + 52, y + rh - 1, lw - 52);
        row_region(lx, y, lw, rh, ly, lh, id);
        prev = c->sort[0];
    }
    (void)prev;
    list_end(&list_contacts, lx, ly, lw, lh);

    /* on the right: a letter up, all letters, a letter down - big enough for a finger while the car shakes */
    {
        float x = CX + CW - 54, bh = (GFX_H - 8 - top - 12) / 3, y = top;
        char t[2] = { letter_here(), 0 };
        for (k = 0; k < 3; k++, y += bh + 6) {
            int id = k == 0 ? ID_LETTERS_PREV : k == 1 ? ID_LETTERS_OPEN : ID_LETTERS_NEXT;
            gfx_round_rect(x, y, 54, bh, 14, pressed == id ? C_CARD_HI : C_CARD);
            if (k == 1) {
                text_center(FONT_BOLD, 24, x + 27, y + 8, C_ACCENT, t);
                text_center(FONT_MEDIUM, 10, x + 27, y + bh - 18, C_TEXT_2, "A \xE2\x80\x93 Z");
            } else icon_begin_chevron(x + 15, y + bh / 2 - 12, k == 0);
            region(x - 4, y - 3, 58 + 12, bh + 6, id);
        }
    }
}

static const char *const keys[12] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "*", "0", "#" };
static const char *const subkeys[12] = { "", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ", "", "+", "" };

static void keypad(float x, float y, float w, float h)
{
    float kw = w / 3, kh = h / 4;
    int k;
    for (k = 0; k < 12; k++) {
        float kx = x + (k % 3) * kw, ky = y + (k / 3) * kh;
        int down = pressed == ID_KEY0 + k;
        gfx_round_rect(kx + 3, ky + 3, kw - 6, kh - 6, 12, down ? C_CARD_HI : C_FIELD);
        text_center(FONT_MEDIUM, 20, kx + kw / 2, ky + (kh - gfx_line_height(20)) / 2 - (subkeys[k][0] ? 5 : 0), C_TEXT, keys[k]);
        if (subkeys[k][0]) {
            gfx_tracking = 1;
            text_center(FONT_SEMIBOLD, 8, kx + kw / 2, ky + kh / 2 + 7, C_MUTED, subkeys[k]);
            gfx_tracking = 0;
        }
        region(kx, ky, kw, kh, ID_KEY0 + k);
    }
}

static void draw_keypad_tab(float top)
{
    float pw = 230, px = CX, ky = top - 4, kh = GFX_H - CY - ky;
    float rx = CX + pw + 14, rw = CW - pw - 14;
    const char *name;
    keypad(px, ky, pw, kh);

    /* number field and buttons on the right */
    gfx_round_rect(rx, ky + 3, rw, 74, 14, C_CARD);
    if (dial[0]) {
        float size = 22;
        while (size > 13 && gfx_text_width(FONT_SEMIBOLD, size, dial) > rw - 20) size -= 1;
        text_center_fit(FONT_SEMIBOLD, size, rx + rw / 2, ky + 3 + 10, rw - 20, C_TEXT, dial);
        name = bt_name_for(dial);
        text_center_fit(FONT_REGULAR, 12, rx + rw / 2, ky + 3 + 40, rw - 20, name[0] ? C_ACCENT : C_MUTED,
                        name[0] ? name : "Unbekannte Nummer");
    } else
        text_center(FONT_REGULAR, 14, rx + rw / 2, ky + 3 + 28, C_MUTED, "Nummer eingeben");

    round_button(rx + rw / 2, ky + kh - 40, 32, ID_DIAL_CALL, C_OK, 0xFFFFFF, IC_PHONE, 26);
    if (dial[0]) {
        int down = pressed == ID_DIAL_DEL;
        gfx_round_rect(rx, ky + 84, rw, 40, 12, down ? C_CARD_HI : C_FIELD);
        icon_c(IC_BACKSPACE, rx + rw / 2 - 11, ky + 84 + 9, 22, 1.8f, C_TEXT_2);
        region(rx, ky + 84, rw, 40, ID_DIAL_DEL);
    }
}

static void draw_phone(void)
{
    float top = CY + 44;
    phone_header();
    if (!phone_connected() && phone_tab != 2) { draw_not_connected(top); return; }
    if (phone_tab == 0) draw_recent(top);
    else if (phone_tab == 1) draw_contacts(top);
    else draw_keypad_tab(top);
}

static void draw_contact(void)
{
    const bt_contact_t *c;
    float y;
    int k;
    if (contact_open < 0 || contact_open >= bt.contact_count) { screen = SCREEN_PHONE; return; }
    c = &bt.contacts[contact_open];
    header("", 1);
    avatar(CX + CW / 2 - 32, CY, 64, c->name);
    text_center_fit(FONT_BOLD, 20, CX + CW / 2, CY + 70, CW - 40, C_TEXT, c->name);
    y = CY + 104;
    for (k = 0; k < c->count; k++) {
        int id = ID_ROW + k;
        float h = 50;
        card(CX, y, CW, h, id);
        gfx_text(FONT_REGULAR, 12, CX + 16, y + 7, C_MUTED, c->type[k][0] ? c->type[k] : "Telefon");
        gfx_text_fit(FONT_SEMIBOLD, 16, CX + 16, y + 23, CW - 90, C_TEXT, c->number[k]);
        gfx_circle(CX + CW - 30, y + h / 2, 17, C_OK);
        icon_c(IC_PHONE, CX + CW - 38, y + h / 2 - 8, 16, 2.2f, 0xFFFFFF);
        y += h + 8;
        if (y > GFX_H - 40) break;
    }
}

/* ---------------------------------------------------------------- Live (ESP32 modem) */

static int live_tab;                   /* 0 search, 1 traffic, 2 fuel */
static int live_editing = 1;           /* keyboard shown */
static int kb_digits;                  /* 0 letters, 1 digits and signs */
static char live_query[96];
static int fuel_kind = 1;              /* 0 e5, 1 e10, 2 diesel */
static const char *const fuel_names[3] = { "e5", "e10", "diesel" };

/* key rows; "<" backspace, "#" switch, " " space, ">" search */
static const char *const kb_letters[4][12] = {
    { "Q", "W", "E", "R", "T", "Z", "U", "I", "O", "P", "\xC3\x9C", NULL },
    { "A", "S", "D", "F", "G", "H", "J", "K", "L", "\xC3\x96", "\xC3\x84", NULL },
    { "Y", "X", "C", "V", "B", "N", "M", "\xC3\x9F", "-", "<", NULL },
    { "#", " ", ">", NULL },
};
static const char *const kb_signs[4][12] = {
    { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", NULL },
    { "-", "/", ".", ",", "&", "'", "(", ")", "+", NULL },
    { "\xC3\xA9", "\xC3\xA8", "\xC3\xA0", "\xC3\xB1", "\xC3\xA7", "<", NULL },
    { "#", " ", ">", NULL },
};

static double km_between(double la1, double lo1, double la2, double lo2)
{
    double r = 3.14159265358979 / 180, dla = (la2 - la1) * r, dlo = (lo2 - lo1) * r;
    double a = sin(dla / 2) * sin(dla / 2) + cos(la1 * r) * cos(la2 * r) * sin(dlo / 2) * sin(dlo / 2);
    return 6371.0 * 2 * atan2(sqrt(a), sqrt(1 - a));
}

static void distance_text(char *out, double lat, double lon)
{
    double km;
    out[0] = 0;
    if (!ui.pos_valid) return;
    km = km_between(ui.pos_lat, ui.pos_lon, lat, lon);
    if (km < 1) sprintf(out, "%d m", (int)(km * 1000 / 10) * 10);
    else if (km < 20) sprintf(out, "%d,%d km", (int)km, (int)(km * 10) % 10);
    else sprintf(out, "%d km", (int)(km + 0.5));
}

static void live_status(float y)
{
    const char *t;
    color_t c;
    if (!settings.esp_port[0] && map_loaded()) { t = "Offline: Stra\xC3\x9F" "en aus der Karte"; c = C_ACCENT; }
    else if (!settings.esp_port[0]) { t = "Kein ESP32 eingerichtet"; c = C_MUTED; }
    else if (!esp_connected(ui.now_ms)) { t = "ESP32 antwortet nicht"; c = C_WARN; }
    else if (!esp.wlan) { t = "ESP32: kein WLAN"; c = C_WARN; }
    else if (!esp.internet) { t = "ESP32: kein Internet"; c = C_WARN; }
    else { t = "Online"; c = C_OK; }
    gfx_circle(CX + 5, y + 8, 4, c);
    gfx_text_fit(FONT_MEDIUM, 12, CX + 14, y + 1, 200, C_MUTED, t);
}

static int live_online(void) { return esp_connected(ui.now_ms) && esp.internet; }

/* ---- places (drive.h): favourites from ziele.txt and the last destinations */
static int live_passenger;                     /* while driving the keyboard is only for a passenger */
static int place_pending = -1;                 /* a favourite whose address is being looked up in the map */
static int goto_pending, goto_retried;                       /* a destination from the iPhone page is being looked up */
static int stop_search;                        /* the results are a stop on the way (fuel, a break) */
/* ---- what a litre costs, for the trip log: the average of the open stations around, kept in the settings; until one
 * was received the ADAC's average for Germany of December 2026 */
static const int fuel_ids[3] = { 1, 0, 2 };    /* settings.fuel_kind (0 E10, 1 E5, 2 diesel) -> fuel_kind */
static unsigned fuel_asked_ms;
static int fuel_asked_kind = -1;               /* settings.fuel_kind of the running or last request */
static int litre_milli(int *known)
{
    static const int adac[3] = { 1840, 1900, 2070 };
    int p = settings.price[settings.fuel_kind];
    if (known) *known = p > 0;
    return p > 0 ? p : adac[settings.fuel_kind];
}
static int trip_cents(const dr_trip_t *t)
{
    if (t->cents > 0) return t->cents;                       /* the price of that day */
    return (int)((long)t->km * t->cons_tenths * litre_milli(NULL) / 10000);      /* km x l/100km x10 = millilitres */
}
static void fuel_ask(void)
{
    int k;
    for (k = 0; k < 3; k++) if (fuel_ids[k] == fuel_kind) fuel_asked_kind = k;
    fuel_asked_ms = ui.now_ms;
    esp_fuel(fuel_names[fuel_kind]);
}
typedef struct { int on; double lat, lon; char name[64]; } stop_t;
static stop_t resume_dest;                     /* the destination before a stop */
#define STOP_Q 3
static stop_t stop_q[STOP_Q];                  /* further stops, in order, before resume_dest */
static int stop_q_n;

static int driving_now(void) { return ui_kmh() >= 10; }

static struct { int open, secs, m; unsigned at; } alt_offer;              /* another way, computed, not taken */
static unsigned keep_until;                                                /* after a detour: "keep the old route" until then */

static void places_save(void)
{
    static char buf[DR_PLACES * 200];
    if (dr_places_format(buf, sizeof buf) < 0) return;
    if (plat_save_text("ziele.txt", buf)) dr_places_dirty = 0;
    else { dr_places_dirty = 0; plat_log("drive: ziele.txt not written"); }
}

static void trips_save(void)
{
    static char buf[DR_TRIPS * 64];
    if (dr_trips_format(buf, sizeof buf) >= 0 && !plat_save_text("fahrten.txt", buf)) plat_log("drive: fahrten.txt not written");
}

static void drive_load(void)
{
    static char buf[8192];
    if (plat_load_text("ziele.txt", buf, sizeof buf) > 0) dr_places_parse(buf);
    if (plat_load_text("fahrten.txt", buf, sizeof buf) > 0) dr_trips_parse(buf);
    if (settings.fuel_kind < 0 || settings.fuel_kind > 2) settings.fuel_kind = 0;
    fuel_kind = fuel_ids[settings.fuel_kind];
    plat_log("drive: %d places, %d trips", dr_place_count, dr_trip_count);
}

static void live_places(float ly)
{
    float lh = GFX_H - ly, rh = 46;
    int idx[DR_PLACES], n = dr_places_order(idx, DR_PLACES), first, k, sug = dr_suggest(ui.hour);
    if (!n) {
        text_center(FONT_SEMIBOLD, 15, CX + CW / 2, ly + 30, C_TEXT, "Noch keine Ziele");
        text_center_fit(FONT_REGULAR, 12, CX + CW / 2, ly + 54, CW - 20, C_MUTED,
                        "Gefahrene Ziele erscheinen hier, Favoriten stehen in ziele.txt");
        return;
    }
    first = list_begin(&list_live, CX, ly, CW, lh, n, rh);
    for (k = first; k < n && k * rh - list_live.scroll < lh; k++) {
        const dr_place_t *p = &dr_places[idx[k]];
        float y = ly + k * rh - list_live.scroll;
        int id = ID_PLACE0 + idx[k];
        char d[16] = "";
        if (pressed == id) gfx_round_rect(CX, y + 2, CW, rh - 4, 10, C_CARD_HI);
        gfx_circle(CX + 22, y + rh / 2, 16, p->fav ? A_NAVI : C_TRACK);
        icon_c(p->fav ? IC_PERSON : IC_CLOCK, CX + 13, y + rh / 2 - 9, 18, 2.0f, 0xFFFFFF);
        if (p->have_pos) distance_text(d, p->lat, p->lon);
        gfx_text_fit(FONT_SEMIBOLD, 15, CX + 48, y + 5, CW - 150, C_TEXT, p->name);
        gfx_text_fit(FONT_REGULAR, 12, CX + 48, y + 25, CW - 150, idx[k] == sug ? C_ACCENT : C_MUTED,
                     idx[k] == sug ? "Vorschlag f\xC3\xBCr jetzt" : p->query[0] ? p->query : "Zuletzt gefahren");
        if (d[0]) text_right(FONT_MEDIUM, 13, CX + CW - 30, y + 14, C_TEXT_2, d);
        icon_c(IC_CHEVRON_R, CX + CW - 26, y + rh / 2 - 8, 16, 2.0f, 0x4A4E56);
        if (k + 1 < n) separator(CX + 48, y + rh - 1, CW - 48);
        row_region(CX, y, CW, rh, ly, lh, id);
    }
    list_end(&list_live, CX, ly, CW, lh);
}

/* ---- Siri (or the Google assistant): the phone's voice recognition over hands-free (nfVR.dll VRState).
 * While it listens, the screen edge glows. */
static struct { int on, asked; unsigned t0, asked_ms; } siri;

void ui_siri_state(int on)
{
    plat_log("siri: phone says %s", on ? "on" : "off");
    if (on && !siri.on) siri.t0 = map_now_ms();
    siri.on = on;
    if (!on) siri.asked = 0;
}

static int siri_active(void)
{
    if (siri.asked && !siri.on && map_now_ms() - siri.asked_ms > 10000) {   /* the phone never said "on" */
        siri.asked = 0;
        plat_log("siri: no answer from the phone");
    }
    if (phone_in_call()) return 0;
    return siri.on || siri.asked;
}

static void siri_toggle(void)
{
    if (!phone_connected()) { ui_toast("Kein Telefon verbunden"); return; }
    if (phone_in_call()) return;
    if (siri_active()) { plat_voice_assist(0); siri.on = siri.asked = 0; return; }
    siri.asked = 1;
    siri.asked_ms = siri.t0 = map_now_ms();
    plat_voice_assist(1);
}

static color_t siri_color(float u)
{
    static const color_t stops[5] = { 0x4F8CFF, 0xB04BFF, 0xFF4FA3, 0xFF8A3D, 0x41D3FF };
    float f;
    int i;
    u -= (float)floor(u);
    f = u * 5;
    i = (int)f;
    return gfx_mix(stops[i % 5], stops[(i + 1) % 5], f - i);
}

/* the glowing edge (like Apple's): colours run round the screen, the glow breathes */
static void draw_siri_glow(void)
{
    const int W = GFX_W, H = GFX_H, seg = 8, layers = 10;
    float t = (map_now_ms() - siri.t0) / 1000.0f, per = 2.0f * (W + H), phase = t * 0.22f;
    float breathe = 0.78f + 0.22f * sinf(t * 2.6f);
    int l, p;
    for (l = 0; l < layers; l++) {
        float fade = 1 - (float)l / layers, a = breathe * fade * fade;
        int d = l * 2;
        gfx_opacity(a);
        for (p = 0; p < W; p += seg) {
            gfx_fill_rect(p, d, seg, 2, siri_color(p / per + phase));
            gfx_fill_rect(p, H - 2 - d, seg, 2, siri_color((W + H + (W - p)) / per + phase));
        }
        for (p = 0; p < H; p += seg) {
            gfx_fill_rect(W - 2 - d, p, 2, seg, siri_color((W + p) / per + phase));
            gfx_fill_rect(d, p, 2, seg, siri_color((2 * W + H + (H - p)) / per + phase));
        }
    }
    gfx_opacity(1);
    {   /* a pill at the bottom: what is going on, a tap ends it */
        float w = 196, x = (W - w) / 2, y = H - 50;
        gfx_round_rect(x, y, w, 36, 18, 0x15171B);
        gfx_circle(x + 20, y + 18, 7, siri_color(phase));
        gfx_circle(x + 20, y + 18, 4, siri_color(phase + 0.3f));
        gfx_text(FONT_SEMIBOLD, 14, x + 36, y + 9, C_TEXT, siri.on ? "Siri h\xC3\xB6rt zu" : "Siri startet\xE2\x80\xA6");
        icon_c(IC_X, x + w - 30, y + 9, 18, 2.2f, C_MUTED);
        region(x, y, w, 36, ID_SIRI);
    }
}

static void live_keyboard(float top)
{
    const char *const (*rows)[12] = kb_digits ? kb_signs : kb_letters;
    float kh = 36, gap = 4, kw = (CW - 10 * gap) / 11.0f;
    int r, k, index = 0;
    for (r = 0; r < 4; r++) {
        int n = 0;
        float x, total = 0, y = top + r * (kh + gap);
        while (n < 12 && rows[r][n]) n++;
        for (k = 0; k < n; k++) {
            const char *t = rows[r][k];
            float w = !strcmp(t, " ") ? kw * 5 + gap * 4 : (!strcmp(t, ">") || !strcmp(t, "#")) ? kw * 2.5f : !strcmp(t, "<") ? kw * 1.6f : kw;
            total += w + (k ? gap : 0);
        }
        x = CX + (CW - total) / 2;
        for (k = 0; k < n; k++, index++) {
            const char *t = rows[r][k];
            int id = ID_KB + index, down = pressed == id, special = !strcmp(t, "<") || !strcmp(t, "#");
            float w = !strcmp(t, " ") ? kw * 5 + gap * 4 : (!strcmp(t, ">") || !strcmp(t, "#")) ? kw * 2.5f : !strcmp(t, "<") ? kw * 1.6f : kw;
            color_t bg = !strcmp(t, ">") ? (down ? C_ACCENT_HI : C_ACCENT) : down ? C_CARD_HI : special ? C_TRACK : C_FIELD;
            gfx_round_rect(x, y, w, kh, 7, bg);
            if (!strcmp(t, "<")) icon_c(IC_BACKSPACE, x + w / 2 - 9, y + kh / 2 - 9, 18, 2.0f, C_TEXT);
            else if (!strcmp(t, ">")) text_center(FONT_SEMIBOLD, 14, x + w / 2, y + 9, C_ON_ACCENT, "Suchen");
            else if (!strcmp(t, "#")) text_center(FONT_SEMIBOLD, 13, x + w / 2, y + 10, C_TEXT, kb_digits ? "ABC" : "123");
            else if (!strcmp(t, " ")) text_center(FONT_MEDIUM, 12, x + w / 2, y + 11, C_MUTED, "Leerzeichen");
            else text_center(FONT_MEDIUM, 16, x + w / 2, y + 8, C_TEXT, t);
            region(x, y, w, kh, id);
            x += w + gap;
        }
    }
}

static const char *kb_key(int index)
{
    const char *const (*rows)[12] = kb_digits ? kb_signs : kb_letters;
    int r, k;
    for (r = 0; r < 4; r++)
        for (k = 0; k < 12 && rows[r][k]; k++)
            if (index-- == 0) return rows[r][k];
    return NULL;
}

static void live_search(float top)
{
    float fy = top, fh = 34;
    int down = pressed == ID_LIVE_FIELD;
    gfx_round_rect(CX, fy, CW, fh, 10, down ? C_CARD_HI : C_FIELD);
    icon_c(IC_SEARCH, CX + 10, fy + 8, 18, 2.2f, C_MUTED);
    if (live_query[0]) gfx_text_fit(FONT_MEDIUM, 15, CX + 36, fy + 8, CW - 80, C_TEXT, live_query);
    else gfx_text(FONT_REGULAR, 15, CX + 36, fy + 8, C_MUTED, live_online() || !map_loaded() ? "Adresse, Ort oder Firma" : "Stra\xC3\x9F" "enname");
    if (live_editing && (ui.now_ms / 500) % 2 == 0)
        gfx_fill_rect((int)(CX + 38 + gfx_text_width(FONT_MEDIUM, 15, live_query)), (int)fy + 8, 2, 18, C_ACCENT);
    region(CX, fy, CW, fh, ID_LIVE_FIELD);
    if (live_query[0]) {                       /* X: empties the field */
        gfx_circle(CX + CW - 20, fy + fh / 2, 10, pressed == ID_LIVE_CLEAR ? C_TEXT_2 : C_TRACK);
        icon_c(IC_X, CX + CW - 29, fy + fh / 2 - 9, 18, 2.2f, C_TEXT);
        region(CX + CW - 42, fy - 4, 42, fh + 8, ID_LIVE_CLEAR);
    }
    if (live_editing && driving_now() && !live_passenger) {     /* moving: typing is for a passenger */
        float by = fy + fh + 6;
        pill_button(CX, by, CW, 30, ID_PASSENGER, C_TRACK, C_TEXT_2, IC_KEYPAD, "Tastatur w\xC3\xA4hrend der Fahrt: ich bin Beifahrer");
        live_places(by + 36);
        return;
    }
    if (live_editing) { live_keyboard(fy + fh + 8); return; }
    if (!live_query[0] && !esp.find_busy && place_pending < 0) { live_places(fy + fh + 6); return; }

    {
        float ly = fy + fh + 6, lh = GFX_H - ly, rh = 48;
        int first, k;
        if (esp.find_busy) { text_center(FONT_MEDIUM, 14, CX + CW / 2, ly + 40, C_MUTED, "Sucht\xE2\x80\xA6"); return; }
        if (esp.error[0] && !esp.hit_count) { text_center_fit(FONT_MEDIUM, 14, CX + CW / 2, ly + 40, CW - 20, C_WARN, esp.error); return; }
        if (!esp.hit_count) { text_center(FONT_MEDIUM, 14, CX + CW / 2, ly + 40, C_MUTED, esp.find_id ? "Nichts gefunden" : ""); return; }
        first = list_begin(&list_live, CX, ly, CW, lh, esp.hit_count, rh);
        for (k = first; k < esp.hit_count && k * rh - list_live.scroll < lh; k++) {
            const esp_hit_t *h = &esp.hits[k];
            float y = ly + k * rh - list_live.scroll;
            char d[16];
            int id = ID_ROW + k;
            if (pressed == id) gfx_round_rect(CX, y + 2, CW, rh - 4, 10, C_CARD_HI);
            distance_text(d, h->lat, h->lon);
            gfx_text_fit(FONT_SEMIBOLD, 15, CX + 8, y + 6, CW - 90, C_TEXT, h->name);
            gfx_text_fit(FONT_REGULAR, 12, CX + 8, y + 27, CW - 90, C_MUTED, h->extra);
            if (d[0]) text_right(FONT_MEDIUM, 13, CX + CW - 30, y + 15, C_TEXT_2, d);
            icon_c(IC_CHEVRON_R, CX + CW - 26, y + rh / 2 - 8, 16, 2.0f, 0x4A4E56);
            if (k + 1 < esp.hit_count) separator(CX + 8, y + rh - 1, CW - 8);
            row_region(CX, y, CW, rh, ly, lh, id);
        }
        list_end(&list_live, CX, ly, CW, lh);
    }
}

static void live_traffic(float top)
{
    float ly = top, lh = GFX_H - ly, rh = 58;
    int first, k, n = 0, show[ESP_TRAFFIC];            /* cameras only with the camera warning switched on */
    for (k = 0; k < esp.trf_count; k++) if (esp.trf[k].kind != 8 || settings.cam_warn) show[n++] = k;
    if (!n) {
        icon_c(IC_CHECK, CX + CW / 2 - 14, ly + 30, 28, 2.4f, C_OK);
        text_center(FONT_SEMIBOLD, 15, CX + CW / 2, ly + 70, C_TEXT, live_online() ? "Keine Meldungen" : "Keine Daten");
        text_center_fit(FONT_REGULAR, 12, CX + CW / 2, ly + 92, CW - 20, C_MUTED,
                        live_online() ? "Auf der Strecke zum Ziel und im Umkreis" : "Verkehr kommt \xC3\xBC" "ber das ESP32-Modem");
        return;
    }
    first = list_begin(&list_live, CX, ly, CW, lh, n, rh);
    for (k = first; k < n && k * rh - list_live.scroll < lh; k++) {
        const esp_traffic_t *t = &esp.trf[show[k]];
        float y = ly + k * rh - list_live.scroll;
        char d[16], badge[24];
        color_t c = t->delay_min >= 10 ? C_RED : t->delay_min > 0 ? C_WARN : C_MUTED;
        gfx_round_rect(CX + 4, y + 10, 52, 24, 6, t->road[0] == 'A' ? 0x1D4FA8 : 0xB58A00);
        text_center_fit(FONT_BOLD, 13, CX + 30, y + 14, 48, 0xFFFFFF, t->road[0] ? t->road : "!");
        gfx_text_fit(FONT_SEMIBOLD, 14, CX + 66, y + 6, CW - 150, C_TEXT, t->text);
        distance_text(d, t->lat, t->lon);
        gfx_text_fit(FONT_REGULAR, 12, CX + 66, y + 30, CW - 150, C_MUTED, d[0] ? d : "");
        if (t->kind == 8) { if (t->delay_min) sprintf(badge, "%d km/h", t->delay_min); else strcpy(badge, "Blitzer"); c = C_MUTED; }
        else if (t->delay_min > 0) sprintf(badge, "+%d min", t->delay_min);
        else strcpy(badge, t->kind == 2 ? "Baustelle" : t->kind == 10 ? "Gesperrt" : "Hinweis");
        text_right(FONT_SEMIBOLD, 14, CX + CW - 8, y + 16, c, badge);
        if (k + 1 < n) separator(CX + 8, y + rh - 1, CW - 8);
    }
    list_end(&list_live, CX, ly, CW, lh);
}

static void live_fuel(float top)
{
    static const char *const labels[3] = { "Super E5", "E10", "Diesel" };
    float ly = top + 40, lh = GFX_H - ly, rh = 50;
    int first, k;
    segments(CX, top, 230, 3, labels, fuel_kind, ID_FUEL0);
    pill_button(CX + CW - 44, top, 44, 30, ID_FUEL_REFRESH, C_CARD, C_TEXT, IC_REFRESH, NULL);
    if (esp.fuel_busy) { text_center(FONT_MEDIUM, 14, CX + CW / 2, ly + 30, C_MUTED, "L\xC3\xA4" "dt\xE2\x80\xA6"); return; }
    if (!esp.price_count) {
        text_center(FONT_MEDIUM, 14, CX + CW / 2, ly + 30, C_MUTED, esp.fuel_id ? "Keine Tankstellen gefunden" : "Preise im Umkreis abrufen: \xE2\x86\xBB");
        return;
    }
    first = list_begin(&list_live, CX, ly, CW, lh, esp.price_count, rh);
    for (k = first; k < esp.price_count && k * rh - list_live.scroll < lh; k++) {
        const esp_price_t *p = &esp.prices[k];
        float y = ly + k * rh - list_live.scroll;
        char price[16], d[40];
        int id = ID_ROW + k;
        if (pressed == id) gfx_round_rect(CX, y + 2, CW, rh - 4, 10, C_CARD_HI);
        sprintf(price, "%d,%02d", p->price_milli / 1000, (p->price_milli % 1000) / 10);
        gfx_text(FONT_BOLD, 20, CX + 8, y + 12, p->open ? C_TEXT : C_MUTED, price);
        gfx_text(FONT_BOLD, 11, CX + 8 + gfx_text_width(FONT_BOLD, 20, price), y + 12, p->open ? C_TEXT : C_MUTED,
                 (char[]){ (char)('0' + p->price_milli % 10), 0 });
        gfx_text_fit(FONT_SEMIBOLD, 14, CX + 90, y + 7, CW - 170, C_TEXT, p->name);
        distance_text(d, p->lat, p->lon);
        if (route.active && !route.arrived && p->open) {     /* on the way: how far along the route */
            double mx, my;
            int m;
            map_geo_to_merc(p->lat, p->lon, &mx, &my);
            if ((m = route_ahead(mx, my, 300)) >= 0) {
                if (m < 1000) sprintf(d, "auf der Route \xC2\xB7 %d m", m / 10 * 10);
                else sprintf(d, "auf der Route \xC2\xB7 %d km", (m + 500) / 1000);
            }
        }
        gfx_text_fit(FONT_REGULAR, 12, CX + 90, y + 27, CW - 170, !strncmp(d, "auf", 3) ? C_OK : C_MUTED, p->open ? d : "geschlossen");
        icon_c(IC_NAVI, CX + CW - 28, y + rh / 2 - 9, 18, 2.0f, A_NAVI);
        if (k + 1 < esp.price_count) separator(CX + 8, y + rh - 1, CW - 8);
        row_region(CX, y, CW, rh, ly, lh, id);
    }
    list_end(&list_live, CX, ly, CW, lh);
}

static void draw_live(void)
{
    static const char *const tabs[3] = { "Suche", "Verkehr", "Tanken" };
    float top = CY + 44;
    char title[24];
    strcpy(title, "Ziel suchen");
    gfx_text(FONT_BOLD, 21, CX, CY + 2, C_TEXT, title);
    segments(CX + CW - 236, CY, 236, 3, tabs, live_tab, ID_LIVE_TAB0);
    if (!(live_tab == 0 && live_editing)) live_status(CY + 26);
    if (live_tab == 0) live_search(top - (live_editing ? 6 : 0));
    else if (live_tab == 1) live_traffic(top + 4);
    else live_fuel(top + 4);
}

static void nav_start_route(double lat, double lon, const char *name);

static void live_pick(double lat, double lon, const char *name)
{
    if (route.active && !route.arrived && (stop_search || live_tab == 2)) {   /* a stop: the old destination waits */
        stop_t *o = resume_dest.on ? NULL : &resume_dest;
        if (!o && stop_q_n < STOP_Q) {                   /* already on the way to a stop: that one comes next */
            memmove(stop_q + 1, stop_q, stop_q_n * sizeof *stop_q);
            stop_q_n++;
            o = &stop_q[0];
        }
        if (o) {
            o->on = 1;
            map_merc_to_geo(route.dest_x, route.dest_y, &o->lat, &o->lon);
            snprintf(o->name, sizeof o->name, "%s", route.dest_name);
        }
    } else if (live_tab == 0) {
        resume_dest.on = 0; stop_q_n = 0;
        dr_place_used(name, lat, lon, ui.hour);
    }
    stop_search = 0;
    ui.dest_lat = lat; ui.dest_lon = lon;
    strncpy(ui.dest_name, name, sizeof ui.dest_name - 1);
    ui.dest_name[sizeof ui.dest_name - 1] = 0;
    esp_set_destination(1, lat, lon);
    plat_log("pick destination \"%s\" %.5f %.5f", name, lat, lon);
    if (map_loaded() && !(settings.use_navit && platform_command(CMD_HAVE_NAVIT))) nav_start_route(lat, lon, name);
    else if (!platform_command(CMD_NAVIT_DEST)) ui_toast("Navit ist nicht installiert");
}

static void copy_str(char *dst, size_t size, const char *src)
{
    strncpy(dst, src, size - 1);
    dst[size - 1] = 0;
}

/* without the ESP32: streets from the map file itself */
static volatile int offline_busy, offline_done, offline_n;
static volatile unsigned offline_ms;
static map_hit_t *offline_res;
static void *offline_job;
static void offline_worker(void *unused)
{
    struct { char q[64]; double x, y; } *j = offline_job;
    unsigned t0 = map_now_ms();
    (void)unused;
    offline_n = map_search(j->q, j->x, j->y, offline_res, 16);
    offline_ms = map_now_ms() - t0;
    map_thread_done();
    offline_done = 1;
}
static void offline_collect(void);
static int live_offline_find(void)
{
    map_hit_t h[16];
    double nx, ny;
    int n, k;
    if (!map_loaded()) return 0;
    if (ui.pos_valid) map_geo_to_merc(ui.pos_lat, ui.pos_lon, &nx, &ny);
    else map_center(&nx, &ny);                                  /* no position yet: middle of the map */
    {   /* the search runs on a worker thread: on the unit it reads the map from slow flash */
        static map_hit_t res[16];
        static struct { char q[64]; double x, y; } job;
        if (offline_busy) return 1;
        copy_str(job.q, sizeof job.q, live_query);
        job.x = nx; job.y = ny;
        offline_busy = 1;
        offline_done = 0;
        offline_res = res;
        offline_job = &job;
        esp.find_busy = 1;
        esp.hit_count = 0;
        esp.error[0] = 0;
        plat_log("search start \"%s\"", live_query);
        if (plat_thread(offline_worker, NULL) != 0) { offline_busy = 0; esp.find_busy = 0; plat_log("search: no thread"); }
        else if (offline_done) offline_collect();          /* preview: ran right away */
        (void)h; (void)n; (void)k;
        return 1;
    }
}

static void offline_collect(void)
{
    map_hit_t *h = offline_res;
    int n = offline_n, k;
    offline_busy = 0;
    offline_done = 0;
    plat_log("search done: %d hits in %u ms", n, offline_ms);
    if (n > (int)(sizeof esp.hits / sizeof esp.hits[0])) n = (int)(sizeof esp.hits / sizeof esp.hits[0]);
    for (k = 0; k < n; k++) {
        esp_hit_t *e = &esp.hits[k];
        map_merc_to_geo(h[k].x, h[k].y, &e->lat, &e->lon);
        copy_str(e->name, sizeof e->name, h[k].name);
        copy_str(e->extra, sizeof e->extra, h[k].extra[0] ? h[k].extra : "Stra\xC3\x9F" "e");
    }
    esp.hit_count = n;
    esp.find_busy = 0;
    esp.error[0] = 0;
    esp.find_id++;                       /* so "Nichts gefunden" shows on no hits */
    if (goto_pending) {                  /* from the iPhone page: the first hit, straight away */
        goto_pending = 0;
        if (n > 0) {
            char t[96], name[64];
            copy_str(name, sizeof name, esp.hits[0].name);
            snprintf(t, sizeof t, "Ziel vom iPhone: %s", name);
            live_query[0] = 0; esp.hit_count = 0;
            live_tab = 0; stop_search = 0;
            live_pick(esp.hits[0].lat, esp.hits[0].lon, name);
            ui_toast(t);
        } else if (!goto_retried && goto_simplify(live_query)) {   /* once more without postcode and commas */
            goto_retried = 1;
            plat_log("esp: destination not found, again as \"%s\"", live_query);
            goto_pending = 1;
            if (!live_offline_find()) { goto_pending = 0; ui_toast_for("Ziel vom iPhone: Suche nicht m\xC3\xB6glich", 10000); }
        } else {
            char t[128];
            snprintf(t, sizeof t, "Nicht gefunden: %s", esp.goto_text);
            ui_toast_for(t, 12000);
        }
        return;
    }
    if (place_pending >= 0) {            /* a favourite: its address is now known, keep it and go */
        int k = place_pending;
        place_pending = -1;
        if (k < dr_place_count && n > 0) {
            char name[40];
            plat_log("drive: favourite %d found in the map", k);
            dr_place_set_pos(k, esp.hits[0].lat, esp.hits[0].lon);
            snprintf(name, sizeof name, "%s", dr_places[k].name);
            live_query[0] = 0;
            esp.hit_count = 0;
            live_pick(dr_places[k].lat, dr_places[k].lon, name);
        } else if (k < dr_place_count) {
            plat_log("drive: favourite %d not in the map", k);
            ui_toast("Adresse nicht in der installierten Karte");
        }
    }
}

static void place_go(int index)
{
    if (index < 0 || index >= dr_place_count) return;
    if (dr_places[index].have_pos) { live_pick(dr_places[index].lat, dr_places[index].lon, dr_places[index].name); return; }
    if (!map_loaded()) { ui_toast("Keine Karte installiert"); return; }
    /* looked up once in the map itself (no internet), then kept in ziele.txt */
    snprintf(live_query, sizeof live_query, "%s", dr_places[index].query);
    place_pending = index;
    live_editing = 0;
    if (!live_offline_find()) { place_pending = -1; ui_toast("Suche nicht m\xC3\xB6glich"); }
}

static int live_key(int index)
{
    const char *t = kb_key(index);
    size_t n = strlen(live_query);
    if (!t) return 0;
    if (!strcmp(t, "#")) kb_digits = !kb_digits;
    else if (!strcmp(t, "<")) {
        while (n > 0 && ((unsigned char)live_query[n - 1] & 0xC0) == 0x80) n--;   /* UTF-8 */
        if (n > 0) n--;
        live_query[n] = 0;
    } else if (!strcmp(t, ">")) {
        if (!live_query[0]) return 1;
        if (!live_online()) {
            if (!live_offline_find()) ui_toast("Suche braucht das ESP32-Modem mit Internet");
            live_editing = 0;
            list_live.scroll = 0;
            return 1;
        }
        esp_find(live_query);
        live_editing = 0;
        list_live.scroll = 0;
    } else if (n + strlen(t) + 1 < sizeof live_query) {
        /* letters: first one and after a space upper case, else lower case */
        int upper = n == 0 || live_query[n - 1] == ' ';
        char c[4];
        strcpy(c, t);
        if (!upper && c[1] == 0 && c[0] >= 'A' && c[0] <= 'Z') c[0] = (char)(c[0] - 'A' + 'a');
        if (!upper && (unsigned char)c[0] == 0xC3 && ((unsigned char)c[1] == 0x9C || (unsigned char)c[1] == 0x96 || (unsigned char)c[1] == 0x84))
            c[1] = (char)((unsigned char)c[1] + 0x20);               /* Ü Ö Ä -> ü ö ä */
        strcat(live_query, c);
    }
    return 1;
}

#ifdef PREVIEW
void live_test_key(int index) { live_key(index); }
void ui_test_live_edit(void) { live_editing = 1; }
void ui_test_car_page(int p) { car_page = p; }
static void open_screen(int s);
void ui_test_screen(int s) { open_screen(s); }
#endif

/* ---------------------------------------------------------------- navigation (own map) */

#define NAV_CARD_W 240                     /* manoeuvre card; the car sits in the middle of the rest */
#define NAV_PANEL_ALPHA 0.8f                /* manoeuvre card and chips over the map */
#define C_PANEL   0x17191D               /* artifact: rgba(11,12,14,0.92); a bit lighter so it lifts off the map */
#define C_SIGN    0x1F55B5               /* German motorway sign blue */
#define C_LANE_OFF 0x4E535B

static float nav_mpp = 2.2f;             /* true metres per pixel, as shown */
static int nav_manual_zoom;              /* the driver zoomed: no auto zoom until "back to the car" */
static int nav_follow = 1, nav_end_open, nav_3d = 1;
static float nav_tilt;                   /* eases to 1 (3D) or 0 */
static double nav_cx, nav_cy;            /* map centre while panning */
static float nav_heading;
static int nav_pan, nav_pan_x0, nav_pan_y0, nav_pan_moved;
static unsigned nav_ctrl_until;               /* map buttons visible until then */
#define NAV_CTRL_MS 6000
static double nav_pan_cx0, nav_pan_cy0;
static unsigned nav_last_tap;
static map_view_t nav_view;
static int nav_traffic = -1;             /* esp.trf index of a message on the route, -1 none */
static int nav_free_limit;               /* speed limit without a route */

/* ---- own speed limits: a tap on the sign corrects the map for this road (kept in tempo.txt) */
#define LIM_FIX_MAX 64
#define LIM_CELL 1000.0                          /* Mercator metres: about 600 m here */
static struct { int kmh, cx, cy; char road[40]; } lim_fix[LIM_FIX_MAX];
static int lim_fix_n, lim_fix_loaded;
static unsigned lim_pick_until;                  /* the row of signs is open until then */
static const int lim_choices[8] = { 30, 50, 60, 70, 80, 100, 120, 0 };   /* 0: as the map says */

static void lim_key(int *cx, int *cy, const char **road)
{
    double x, y;
    map_geo_to_merc(ui.pos_lat, ui.pos_lon, &x, &y);
    *cx = (int)floor(x / LIM_CELL); *cy = (int)floor(y / LIM_CELL);
    *road = route.active && route.on_route ? (route.current_street[0] ? route.current_street : route.current_ref) : "";
}

static void lim_fix_load(void)
{
    char buf[4096], *p = buf;
    lim_fix_loaded = 1;
    if (plat_load_text("tempo.txt", buf, sizeof buf) <= 0) return;
    while (*p && lim_fix_n < LIM_FIX_MAX) {
        char *e = strchr(p, '\n');
        int k = lim_fix_n, n = 0;
        if (e) *e = 0;
        if (sscanf(p, "%d|%d|%d|%n", &lim_fix[k].kmh, &lim_fix[k].cx, &lim_fix[k].cy, &n) == 3 && n > 0) {
            copy_str(lim_fix[k].road, sizeof lim_fix[k].road, p + n);
            { size_t l = strlen(lim_fix[k].road); if (l && lim_fix[k].road[l - 1] == '\r') lim_fix[k].road[l - 1] = 0; }
            lim_fix_n++;
        }
        if (!e) break;
        p = e + 1;
    }
}

static int lim_fix_find(void)
{
    int cx, cy, k;
    const char *road;
    if (!lim_fix_loaded) lim_fix_load();
    if (!lim_fix_n || !ui.pos_valid) return -1;
    lim_key(&cx, &cy, &road);
    for (k = 0; k < lim_fix_n; k++)
        if (lim_fix[k].cx == cx && lim_fix[k].cy == cy && !strcmp(lim_fix[k].road, road)) return k;
    return -1;
}

static void lim_fix_set(int kmh)
{
    static char buf[LIM_FIX_MAX * 64];
    int k = lim_fix_find(), n = 0, cx, cy;
    const char *road;
    if (!ui.pos_valid) return;
    lim_key(&cx, &cy, &road);
    if (kmh == 0) { if (k >= 0) lim_fix[k] = lim_fix[--lim_fix_n]; }
    else {
        if (k < 0) {
            if (lim_fix_n == LIM_FIX_MAX) memmove(lim_fix, lim_fix + 1, --lim_fix_n * sizeof *lim_fix);   /* the oldest goes */
            k = lim_fix_n++;
        }
        lim_fix[k].kmh = kmh; lim_fix[k].cx = cx; lim_fix[k].cy = cy;
        copy_str(lim_fix[k].road, sizeof lim_fix[k].road, road);
    }
    buf[0] = 0;
    for (k = 0; k < lim_fix_n; k++)
        n += snprintf(buf + n, sizeof buf - n, "%d|%d|%d|%s\r\n", lim_fix[k].kmh, lim_fix[k].cx, lim_fix[k].cy, lim_fix[k].road);
    if (!plat_save_text("tempo.txt", buf)) plat_log("nav: tempo.txt not written");
    plat_log("nav: own speed limit %d here (%d kept)", kmh, lim_fix_n);
}

/* the speed limit that counts here: an own correction first, then the map */
static int nav_limit(void)
{
    int k = lim_fix_find();
    if (k >= 0) return lim_fix[k].kmh;
    return route.active ? route.maxspeed : nav_free_limit;
}

/* ---- night: after sunset the map gets darker (sun from date, place and clock, no internet) */
static int sun_down(void)
{
    double lat, lon, n, decl, cosh_, h, b, eq, noon, rise, set, local;
    int m = ui.date_month, d = ui.date_day, tz;
    static const int start[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    if (!ui.pos_valid || m < 1 || m > 12 || d < 1) return ui.hour < 7 || ui.hour >= 19;   /* no place or date yet: by the clock */
    lat = ui.pos_lat * 3.14159265 / 180; lon = ui.pos_lon;
    n = start[m - 1] + d;
    decl = 23.44 * sin(2 * 3.14159265 * (284 + n) / 365) * 3.14159265 / 180;
    cosh_ = (sin(-0.833 * 3.14159265 / 180) - sin(lat) * sin(decl)) / (cos(lat) * cos(decl));
    if (cosh_ <= -1) return 0;                    /* the sun does not set */
    if (cosh_ >= 1) return 1;
    h = atan2(sqrt(1 - cosh_ * cosh_), cosh_) * 180 / 3.14159265;   /* acos, with what the unit already uses */
    b = 2 * 3.14159265 * (n - 81) / 364;
    eq = 9.87 * sin(2 * b) - 7.53 * cos(b) - 1.5 * sin(b);
    tz = (m > 3 && m < 10) || (m == 3 && d >= 25) || (m == 10 && d < 25) ? 120 : 60;   /* summer time, about (Germany) */
    noon = 720 - 4 * lon - eq + tz;
    rise = noon - 4 * h; set = noon + 4 * h;
    local = ui.hour * 60 + ui.minute;
    return local < rise - 10 || local > set + 20;  /* a little after sunset, until shortly before sunrise */
}

/* the map darker at night (dark look only) */
static int night_now(void) { return !settings.night_off && !gfx_theme_light() && sun_down(); }

/* light or dark look: settings.theme 0 = by the sun, 1 = always light, 2 = always dark */
static void theme_pick(void)
{
    static int last = -1;
    int light = settings.theme == 1 || (settings.theme == 0 && !sun_down());
    if (light != last) { last = light; plat_log("look: %s", light ? "light" : "dark"); }
    gfx_theme(light);
    map_set_light(light);
}
static int tunnel_on, tunnel_m, tunnel_said;          /* no GPS (tunnel): moving on along the route with the car's speed */
static unsigned tunnel_ms;
static unsigned ice_until, break_until, fuel_ok_until;   /* hint chips shown until then */
static int park_offered;                 /* 1 = the parking search was offered for this route and used */

/* the car between two position fixes (navigon sends about one a second): glide, don't jump */
static double fix_x, fix_y, from_x, from_y, disp_x, disp_y;
static float from_h, to_h, disp_h;
static unsigned anim_t0, anim_dur, last_fix_ms, last_pos_seen;
static int have_disp, nav_animating, est_kmh;
static float nav_course = -1;            /* direction of travel from the GPS, also away from the route; -1 unknown */
static double course_x, course_y;

/* first traffic message ahead within ~300 m of the route */
/* metres along the route to a message, -1 = not on it. With a second point both must lie on the route and in our
 * direction: that leaves out side streets and the other carriageway. 🟡 TomTom does not document that its lines run
 * with the traffic. */
static int trf_route_m(const esp_traffic_t *t)
{
    double x, y;
    int a, b, two = t->lat2 != t->lat || t->lon2 != t->lon;
    map_geo_to_merc(t->lat, t->lon, &x, &y);
    a = route_ahead(x, y, two ? 40 : 30);
    if (a < 0 || !two) return a;
    map_geo_to_merc(t->lat2, t->lon2, &x, &y);
    b = route_ahead(x, y, 40);
    return b > a ? a : -1;
}

static int nav_find_traffic(void)
{
    int t, best = -1, best_m = 1 << 30;
    for (t = 0; t < esp.trf_count; t++) {
        int m = esp.trf[t].kind == 8 ? -1 : trf_route_m(&esp.trf[t]);          /* cameras have their own card */
        if (m >= 0 && m < best_m) { best = t; best_m = m; }
    }
    return best;
}

static int own_nav(void) { return map_loaded(); }

static void nav_position(double *x, double *y)
{
    map_geo_to_merc(ui.pos_lat, ui.pos_lon, x, y);
}

static float angle_diff(float a, float b)        /* b - a in -180..180 */
{
    float d = b - a;
    while (d > 180) d -= 360;
    while (d < -180) d += 360;
    return d;
}

/* ---- symbols */

/* one arm of a turn arrow at `deg` (0 = straight on, + = right), from the stem top at (12, 12) */
static void arrow_arm(float deg, float len)
{
    float a = deg * 3.14159f / 180, ex = 12 + len * sinf(a), ey = 12 - len * cosf(a), b1 = a + 2.5f, b2 = a - 2.5f;
    icon_line(12, 12, ex, ey);
    icon_line(ex, ey, ex + 4.2f * sinf(b1), ey - 4.2f * cosf(b1));
    icon_line(ex, ey, ex + 4.2f * sinf(b2), ey - 4.2f * cosf(b2));
}

static float man_angle(int type)
{
    switch (type) {
    case MAN_SLIGHT_LEFT: case MAN_KEEP_LEFT: case MAN_EXIT_LEFT: return -40;
    case MAN_LEFT: return -90;
    case MAN_SHARP_LEFT: return -135;
    case MAN_SLIGHT_RIGHT: case MAN_KEEP_RIGHT: case MAN_EXIT_RIGHT: return 40;
    case MAN_RIGHT: return 90;
    case MAN_SHARP_RIGHT: return 135;
    default: return 0;
    }
}

/* manoeuvre symbol in the 24-unit icon grid */
static void nav_arrow_shapes(int type, int exit_no, float x, float y, float s, color_t c);
static void nav_arrow(int type, int exit_no, float x, float y, float s, color_t c)
{
    icon_key(ikey(2, type, exit_no, s, 2.6f));
    nav_arrow_shapes(type, exit_no, x, y, s, c);
    icon_key(0);
}
static void nav_arrow_shapes(int type, int exit_no, float x, float y, float s, color_t c)
{
    icon_begin(x, y, s, 2.6f);
    switch (type) {
    case MAN_ARRIVE:
        icon_ring(12, 10, 5.5f);
        icon_fill_circle(12, 10, 2.2f);
        icon_line(12, 15.5f, 12, 21);
        break;
    case MAN_ROUNDABOUT: {
        float t = (-90 + 72 * (exit_no > 4 ? 4 : exit_no)) * 3.14159f / 180;
        icon_ring(12, 12, 5);
        icon_line(12, 22, 12, 17);
        icon_line(12 + 5 * cosf(t), 12 + 5 * sinf(t), 12 + 10.5f * cosf(t), 12 + 10.5f * sinf(t));
        break;
    }
    case MAN_UTURN:
        icon_line(15, 21, 15, 9);
        icon_arc(11.5f, 9, 3.5f, 0, -180);
        icon_line(8, 9, 8, 15);
        icon_line(8, 16, 5, 12.5f); icon_line(8, 16, 11, 12.5f);
        break;
    case MAN_EXIT_LEFT: case MAN_EXIT_RIGHT: case MAN_KEEP_LEFT: case MAN_KEEP_RIGHT: {
        /* a fork: the road straight on thin, our branch with the head */
        float side = (type == MAN_EXIT_RIGHT || type == MAN_KEEP_RIGHT) ? 1 : -1;
        icon_line(12, 21, 12, 12);
        icon_end(c);
        icon_begin(x, y, s, 1.6f);
        icon_line(12, 12, 12 - 3 * side, 3.5f);
        icon_end(gfx_mix(c, 0x000000, 0.55f));
        icon_begin(x, y, s, 2.6f);
        arrow_arm(40 * side, 8.5f);
        break;
    }
    default:
        icon_line(12, 21, 12, 12);
        arrow_arm(man_angle(type), type == MAN_STRAIGHT || type == MAN_NONE ? 8.5f : 8);
    }
    icon_end(c);
}

/* one lane: every arrow painted on it */
static void lane_icon(int bits, float x, float y, float s, color_t c)
{
    icon_key(ikey(3, bits, 0, s, 2.3f));
    icon_begin(x, y, s, 2.3f);
    icon_line(12, 21, 12, 12);
    if (!bits) bits = LANE_THROUGH;
    if (bits & LANE_THROUGH) arrow_arm(0, 8.5f);
    if (bits & LANE_SLIGHT_LEFT) arrow_arm(-40, 7.5f);
    if (bits & LANE_LEFT) arrow_arm(-90, 7);
    if (bits & LANE_SHARP_LEFT) arrow_arm(-135, 6.5f);
    if (bits & LANE_SLIGHT_RIGHT) arrow_arm(40, 7.5f);
    if (bits & LANE_RIGHT) arrow_arm(90, 7);
    if (bits & LANE_SHARP_RIGHT) arrow_arm(135, 6.5f);
    if (bits & LANE_UTURN) { icon_arc(9.5f, 9, 2.5f, 0, -180); icon_line(7, 9, 7, 13); }
    icon_end(c);
    icon_key(0);
}

/* German road number plates: A blue, B yellow, E green, others white. Returns the width. */
static float road_shield(float x, float y, float h, const char *ref, int draw)
{
    float fs = h * 0.6f, w = gfx_text_width(FONT_BOLD, fs, ref) + h * 0.55f;
    color_t bg = 0xF2F2F2, fg = 0x111111;
    if (ref[0] == 'A' && ref[1] == ' ') { bg = 0x1E5BB8; fg = 0xFFFFFF; }
    else if (ref[0] == 'B' && ref[1] == ' ') { bg = 0xF5C400; fg = 0x111111; }
    else if (ref[0] == 'E' && ref[1] == ' ') { bg = 0x1A7F3C; fg = 0xFFFFFF; }
    if (draw) {
        if (bg == 0x1E5BB8) gfx_round_rect(x - 1, y - 1, w + 2, h + 2, h * 0.22f + 1, 0xFFFFFF);   /* white rim */
        gfx_round_rect(x, y, w, h, h * 0.22f, bg);
        gfx_text(FONT_BOLD, fs, x + h * 0.275f, y + (h - gfx_line_height(fs)) / 2, fg, ref);
    }
    return w;
}

/* several numbers ("A 270 · B 74" or "A 1 / E 37"): plates in a row; returns the width */
static float road_shields_raw(float x, float y, float h, const char *refs, float max_w);
static float road_shields(float x, float y, float h, const char *refs, float max_w)
{
    float w;
    gfx_keep(1);                         /* road signs look the same by day and night */
    w = road_shields_raw(x, y, h, refs, max_w);
    gfx_keep(0);
    return w;
}
static float road_shields_raw(float x, float y, float h, const char *refs, float max_w)
{
    char one[24];
    float at = 0;
    while (*refs) {
        size_t n = 0;
        while (*refs == ' ' || *refs == '/' || (unsigned char)*refs == 0xC2 || (unsigned char)*refs == 0xB7) refs++;
        while (refs[n] && refs[n] != '/' && (unsigned char)refs[n] != 0xC2 && n < sizeof one - 1) n++;
        while (n > 0 && refs[n - 1] == ' ') n--;
        if (!n) break;
        memcpy(one, refs, n); one[n] = 0;
        refs += n;
        {
            float w = road_shield(0, 0, h, one, 0);
            if (at + w > max_w) break;
            road_shield(x + at, y, h, one, 1);
            at += w + 5;
        }
    }
    return at > 0 ? at - 5 : 0;
}

/* round speed limit sign; 255 = no limit (grey diagonal) */
static void limit_sign_raw(float cx, float cy, float r, int kmh);
static void limit_sign(float cx, float cy, float r, int kmh)
{
    gfx_keep(1);
    limit_sign_raw(cx, cy, r, kmh);
    gfx_keep(0);
}
static void limit_sign_raw(float cx, float cy, float r, int kmh)
{
    gfx_circle(cx, cy, r + 1.5f, gfx_theme_light() ? 0xB4B8BE : 0x0B0C0E);
    gfx_circle(cx, cy, r, 0xFFFFFF);
    if (kmh == 255) {
        int k;
        for (k = -1; k <= 1; k++) {
            icon_begin(cx - r, cy - r, 2 * r, 1.4f);
            icon_line(5 + k * 2.6f, 19 + k * 2.6f, 19 + k * 2.6f, 5 + k * 2.6f);
            icon_end(0x6E737B);
        }
        return;
    }
    gfx_circle(cx, cy, r - r * 0.2f, 0xE0262E);
    gfx_circle(cx, cy, r - r * 0.2f - r * 0.07f, 0xFFFFFF);
    {
        char t[8];
        float fs = kmh >= 100 ? r * 0.78f : r * 0.95f;
        sprintf(t, "%d", kmh);
        text_center(FONT_BOLD, fs, cx, cy - gfx_line_height(fs) / 2, 0x111111, t);
    }
}

/* the car: an arrow pointing where we go (turned against the map). Angle and squash in steps, so
 * the shape comes from the icon cache: while following, the map turns and the arrow never does. */
static void car_arrow(float sx, float sy, float rel_deg, float squash)
{
    static const float base[8] = { 0, -9.5f, 7.5f, 8, 0, 4, -7.5f, 8 };
    int step = (int)floorf(rel_deg / 5 + 0.5f), sq = (int)(squash * 16 + 0.5f), k;
    float a, ca, sa, p[8], q[8];
    step = (step % 72 + 72) % 72;
    a = step * 5 * 3.14159f / 180; ca = cosf(a); sa = sinf(a); squash = sq / 16.0f;
    for (k = 0; k < 4; k++) {
        float x = base[2 * k], y = base[2 * k + 1];
        p[2 * k] = 12 + x * ca - y * sa;
        p[2 * k + 1] = 12 + (x * sa + y * ca) * squash;
        q[2 * k] = 12 + (x * ca - y * sa) * 0.62f;
        q[2 * k + 1] = 12 + (x * sa + y * ca) * 0.62f * squash;
    }
    gfx_circle(sx, sy + 2, 15, gfx_mix(0x000000, C_PANEL, 0.4f));
    icon_key(ikey(4, step, sq, 34, 0));
    icon_begin(sx - 17, sy - 17, 34, 0);
    icon_fill_poly(p, 4);
    icon_end(0xF5F5F2);
    icon_begin(sx - 17, sy - 17, 34, 0);
    icon_fill_poly(q, 4);
    icon_end(C_ACCENT);
    icon_key(0);
}

static void format_distance(char *out, int m)
{
    if (m < 0) m = 0;
    if (m >= 10000) sprintf(out, "%d km", (m + 500) / 1000);
    else if (m >= 1000) sprintf(out, "%d,%d km", m / 1000, (m % 1000) / 100);
    else if (m >= 300) sprintf(out, "%d m", (m + 25) / 50 * 50);
    else sprintf(out, "%d m", (m + 5) / 10 * 10);
}

static const char *man_text(int type)
{
    switch (type) {
    case MAN_LEFT: return "Links abbiegen";
    case MAN_RIGHT: return "Rechts abbiegen";
    case MAN_SLIGHT_LEFT: return "Leicht links";
    case MAN_SLIGHT_RIGHT: return "Leicht rechts";
    case MAN_SHARP_LEFT: return "Scharf links";
    case MAN_SHARP_RIGHT: return "Scharf rechts";
    case MAN_KEEP_LEFT: return "Links halten";
    case MAN_KEEP_RIGHT: return "Rechts halten";
    case MAN_EXIT_LEFT: case MAN_EXIT_RIGHT: return "Ausfahrt nehmen";
    case MAN_UTURN: return "Wenden";
    case MAN_ROUNDABOUT: return "Kreisverkehr";
    case MAN_ARRIVE: return "Ziel";
    default: return "Geradeaus";
    }
}

static void map_button(float cx, float cy, int id, int ic, const char *text)
{
    int down = pressed == id;
    gfx_circle(cx, cy, 23, 0x0B0C0E);
    gfx_circle(cx, cy, 22, down ? C_CARD_HI : C_PANEL);
    if (text) text_center(FONT_BOLD, text[1] == 'D' ? 14 : 20, cx, cy - (text[1] == 'D' ? 9 : 13), C_TEXT, text);
    else icon_c(ic, cx - 9, cy - 9, 18, 2.2f, C_TEXT);
    region(cx - 27, cy - 27, 54, 54, id);           /* big: it is tapped while driving */
}

/* which side of the road the destination lies on: the last piece of the route against the destination point.
 * 1 left, 2 right, 0 not to say (on the line, or the route ends far from it). Mercator y grows northwards. */
static int dest_side(void)
{
    const double *xy;
    int n = route_points(&xy);
    double dx, dy, vx, vy, len, cross;
    if (n < 2 || !route.active) return 0;
    dx = xy[2 * n - 2] - xy[2 * n - 4]; dy = xy[2 * n - 1] - xy[2 * n - 3];
    vx = route.dest_x - xy[2 * n - 4]; vy = route.dest_y - xy[2 * n - 3];
    len = sqrt(dx * dx + dy * dy);
    if (len < 1e-6) return 0;
    cross = (dx * vy - dy * vx) / len;                       /* distance of the point from the line, + = left */
    if (fabs(cross) < 4 * 1.5 || fabs(cross) > 150 * 1.5) return 0;   /* roughly 4 .. 150 m (Mercator m here ~1.5 real) */
    return cross > 0 ? 1 : 2;
}

/* ---- junction view: big lanes or the roundabout, shortly before a manoeuvre where it is easy to go wrong */
static int junction_due(void)
{
    if (!route.active || route.arrived || !route.on_route || route.next_m > 400 || route.next_m < 5) return 0;
    return route.next_type == MAN_ROUNDABOUT || route.lane_count > 1;
}

static float draw_junction(float x, float y, float w)
{
    float h = 118, cx = x + w / 2;
    char d[24];
    gfx_opacity(NAV_PANEL_ALPHA);
    gfx_round_rect(x, y, w, h, 16, C_PANEL);
    gfx_opacity(1);
    if (route.next_type == MAN_ROUNDABOUT) {               /* the circle, the way in from below, our exit lit */
        int n = route.next_exit + 1 < 4 ? 4 : route.next_exit + 1, k;
        float r = 30, cy = y + 52, step = 300.0f / n, a;
        for (k = 1; k <= n; k++) {
            float ang = (90 - k * step) * 3.14159265f / 180;
            int mine = k == route.next_exit;
            icon_begin(cx - 50, cy - 50, 100, mine ? 1.6f : 1.0f);
            icon_line(12 + 7.2f * cosf(ang), 12 + 7.2f * sinf(ang), 12 + 11.5f * cosf(ang), 12 + 11.5f * sinf(ang));
            icon_end(mine ? C_ACCENT : 0x5A5F68);
        }
        for (a = 0; a < 360; a += 6)
            gfx_circle(cx + r * cosf(a * 3.14159265f / 180), cy + r * sinf(a * 3.14159265f / 180), 4, 0x5A5F68);
        for (a = 90; a >= 90 - route.next_exit * step; a -= 4)   /* our way round, counter-clockwise */
            gfx_circle(cx + r * cosf(a * 3.14159265f / 180), cy + r * sinf(a * 3.14159265f / 180), 4.5f, C_ACCENT);
        gfx_round_rect(cx - 3, cy + r, 6, 22, 3, C_ACCENT);
        sprintf(d, "%d. Ausfahrt", route.next_exit);
        text_center(FONT_BOLD, 13, cx, y + h - 22, C_TEXT, d);
    } else {                                                /* lanes, large */
        int k, n = route.lane_count;
        float lw = (w - 16) / n, s = lw - 8 > 40 ? 40 : lw - 8;
        for (k = 0; k < n; k++) {
            int on = route.lane_use >> k & 1;
            float lx = x + 8 + k * lw;
            if (on) gfx_round_rect(lx + 2, y + 12, lw - 4, s + 22, 8, 0x1E4A8A);
            lane_icon(route.lane_turn[k], lx + (lw - s) / 2, y + 22, s, on ? C_TEXT : C_LANE_OFF);
            if (k) { int dy; for (dy = 0; dy < (int)s + 16; dy += 9) gfx_fill_rect((int)lx, (int)y + 14 + dy, 2, 5, 0x5A5F68); }
        }
        text_center(FONT_SEMIBOLD, 12, cx, y + h - 40, C_TEXT, "Spur w\xC3\xA4hlen");
    }
    if (route.next_type != MAN_ROUNDABOUT) {
        format_distance(d, route.next_m);
        text_center(FONT_MEDIUM, 11, cx, y + h - 20, C_MUTED, d);
    }
    return h + 6;
}

/* ---- the manoeuvre card (top left): arrow + distance + street, the blue sign, the lanes */
static float draw_man_card(float x, float y, float w)
{
    char d[24], line[96];
    int show_sign = route.sign[0] || route.exit_ref[0];
    int show_lanes = route.lane_count > 1 && route.next_m < 1500;
    float h = 70 + (show_sign ? 50 : 0) + (show_lanes ? 38 : 0), top = y;
    gfx_opacity(NAV_PANEL_ALPHA);                 /* the map shows through a little */
    gfx_round_rect(x, y, w, h, 16, C_PANEL);
    gfx_opacity(1);

    nav_arrow(route.next_type, route.next_exit, x + 10, y + 13, 44, C_ACCENT);
    format_distance(d, route.next_m);
    gfx_text(FONT_BOLD, 28, x + 64, y + 9, C_TEXT, d);
    if (route.next_type == MAN_ROUNDABOUT)
        sprintf(line, "%d. Ausfahrt%s%s", route.next_exit, route.next_street[0] ? " \xC2\xB7 " : "", route.next_street);
    else if (route.next_street[0] && strcmp(route.next_street, route.next_ref))
        strcpy(line, route.next_street);
    else if (route.next_type == MAN_ARRIVE && dest_side())
        strcpy(line, dest_side() == 1 ? "Ziel liegt links" : "Ziel liegt rechts");
    else if (!route.next_ref[0] || route.next_type == MAN_ARRIVE)
        strcpy(line, route.next_type == MAN_ARRIVE && route.next_street[0] ? route.next_street : man_text(route.next_type));
    else
        line[0] = 0;
    {
        float lx = x + 64, avail = w - 76;
        if (route.next_ref[0] && route.next_type != MAN_ARRIVE) {
            float sw = road_shields(lx, y + 44, 18, route.next_ref, avail * 0.6f);
            if (sw > 0) { lx += sw + 7; avail -= sw + 7; }
        }
        if (line[0]) gfx_text_fit(FONT_MEDIUM, 14, lx, y + 44, avail, 0xC7C9CD, line);
    }
    y += 70;

    if (show_sign) {                      /* blue signpost, like the real one above the motorway */
        float sx = x + 8, sw = w - 16, tx = sx + 10;
        gfx_keep(1);
        gfx_round_rect(sx, y - 2, sw, 46, 9, C_SIGN);
        if (route.exit_ref[0]) {
            char ex[16];
            float ew;
            sprintf(ex, "%s", route.exit_ref);
            ew = gfx_text_width(FONT_BOLD, 13, ex) + 12;
            gfx_round_rect(tx, y + 4, ew, 18, 4, 0xFFFFFF);
            gfx_text(FONT_BOLD, 13, tx + 6, y + 5, C_SIGN, ex);
            tx += ew + 8;
        }
        gfx_text_fit(FONT_SEMIBOLD, 13, tx, y + 5, sx + sw - tx - 8, 0xFFFFFF,
                     route.sign[0] ? route.sign : "Ausfahrt");
        if (route.sign_ref[0]) road_shields(sx + 10, y + 24, 16, route.sign_ref, sw - 20);
        else if (route.exit_ref[0]) gfx_text(FONT_REGULAR, 11, sx + 10, y + 26, 0xC9D8F2, "Ausfahrt");
        gfx_keep(0);
        y += 50;
    }
    if (show_lanes) {                     /* lanes: the right ones white */
        int k, n = route.lane_count;
        float lw = 30, total = n * lw, lx = x + (w - total) / 2;
        if (total > w - 16) { lw = (w - 16) / n; total = n * lw; lx = x + 8; }
        gfx_fill_rect((int)x + 12, (int)y - 1, (int)w - 24, 1, 0x2A2D33);
        for (k = 0; k < n; k++) {
            int on = route.lane_use >> k & 1;
            lane_icon(route.lane_turn[k], lx + k * lw + (lw - 26) / 2, y + 5, 26, on ? C_TEXT : C_LANE_OFF);
            if (k) {
                int dy;
                for (dy = 0; dy < 26; dy += 7)
                    gfx_fill_rect((int)(lx + k * lw), (int)y + 6 + dy, 1, 4, 0x3A3E45);
            }
        }
        y += 38;
    }
    return top + h;
}

static void draw_hazard_card(void);
static float hazard_card_bottom(void);

/* arrival as minutes since midnight; stays until it is really off, so it does not jump to and fro */
static int remote_tick(void);
static void nav_end_all(void);
static int nav_arrival_minute(void)
{
    static int shown = -1;
    int s = ui.hour * 3600 + ui.minute * 60 + 30 + route.left_s, d = s - (shown * 60 + 30);
    if (d > 43200) d -= 86400; else if (d < -43200) d += 86400;
    if (shown < 0 || d > 50 || d < -50) shown = s / 60 % 1440;
    return shown;
}

static void draw_calculating(void);
#define ECO_GREEN 0x30D158
static color_t eco_color(int score) { return score >= 70 ? ECO_GREEN : score >= 45 ? C_WARN : 0xFF7A45; }

/* a hint over the map (CarPlay style): dot, title, a second line, optional tap; returns the height used */
static float nav_chip(float x, float y, float w, color_t dot, const char *title, const char *line, int id)
{
    gfx_opacity(NAV_PANEL_ALPHA);
    gfx_round_rect(x, y, w, 42, 12, pressed == id && id ? C_CARD_HI : C_PANEL);
    gfx_opacity(1);
    gfx_circle(x + 13, y + 13, 4, dot);
    gfx_text_fit(FONT_SEMIBOLD, 12, x + 24, y + 5, w - (id ? 40 : 30), C_TEXT, title);
    gfx_text_fit(FONT_REGULAR, 11, x + 24, y + 22, w - (id ? 40 : 30), 0xC7C9CD, line);
    if (id) { icon_c(IC_CHEVRON_R, x + w - 20, y + 13, 16, 2.0f, C_MUTED); region(x, y, w, 42, id); }
    return 48;
}

/* the hints that matter now, top to bottom from y while they fit above `bottom` */
static float nav_hints(float x, float y, float w, float bottom)
{
    char t[64];
    unsigned now = ui.now_ms;                    /* the same clock as the *_until times */
    if (tunnel_on && y + 42 <= bottom) y += nav_chip(x, y, w, C_ACCENT, "Kein GPS", "Position gesch\xC3\xA4tzt", 0);
    float y0 = y;
    if (y + 42 <= bottom) bottom = y + 2 * 48 - 6 < bottom ? y + 2 * 48 - 6 : bottom;   /* two at most: the map stays visible */
    if (route.active && !route.arrived && ui.car.now_valid && ui.car.range_km > 0 && y + 42 <= bottom) {
        int rest, f = dr_fuel_check(ui.car.range_km, route.left_m / 1000, &rest);
        if (f == 2) y += nav_chip(x, y, w, C_RED, "Tank reicht nicht", "Tankstelle suchen", ID_NAV_FUEL);
        else if (f == 1) { sprintf(t, "ca. %d km Rest", rest); y += nav_chip(x, y, w, C_WARN, "Tank knapp", t, ID_NAV_FUEL); }
        else if (f == 0 && now < fuel_ok_until) { sprintf(t, "ca. %d km Rest am Ziel", rest); y += nav_chip(x, y, w, C_OK, "Tank reicht", t, 0); }
    }
    if (now < break_until && y + 42 <= bottom) y += nav_chip(x, y, w, C_WARN, "2 Stunden gefahren", "Rastplatz suchen", ID_NAV_BREAK);
    if (route.active && !route.arrived && route.left_m < 1000 && !park_offered && live_online() && y + 42 <= bottom)
        y += nav_chip(x, y, w, A_NAVI, "Gleich am Ziel", "Parkplatz suchen", ID_NAV_PARK);
    if (now < ice_until && ui.car.outside_valid && y + 42 <= bottom) {
        char v[16];
        tenths(v, ui.car.outside_tenths);
        sprintf(t, "%s \xC2\xB0" "C au\xC3\x9F" "en", v);
        y += nav_chip(x, y, w, 0x7CC4FF, "Gl\xC3\xA4ttegefahr", t, 0);
    }
    if (dr_eco.hint && !settings.eco_off && y == y0 && y + 42 <= bottom) {   /* fuel tips only when nothing else is shown */
        const char *a = "", *b = "";
        switch (dr_eco.hint) {
        case DR_ECO_UPSHIFT: a = "Hochschalten"; sprintf(t, "in den %d. Gang", dr_eco.hint_gear); b = t; break;
        case DR_ECO_RPM: a = "Fr\xC3\xBCher hochschalten"; b = "unter 2.500 U/min bleiben"; break;
        case DR_ECO_GENTLE: a = "Sanfter beschleunigen"; b = "z\xC3\xBCgig, aber nicht voll"; break;
        case DR_ECO_ANTICIPATE: a = "Fr\xC3\xBCher vom Gas"; b = "rollen lassen statt bremsen"; break;
        case DR_ECO_COAST: a = "Gut: Schubabschaltung"; b = "rollen mit Gang = 0 Liter"; break;
        case DR_ECO_IDLE: a = "Motor l\xC3\xA4uft im Stand"; b = "bei l\xC3\xA4ngerem Warten ausmachen"; break;
        case DR_ECO_FAST: a = "Etwas langsamer"; b = "\xC3\xBC" "ber 130 steigt der Verbrauch stark"; break;
        }
        y += nav_chip(x, y, w, ECO_GREEN, a, b, 0);
    }
    return y;
}

static void draw_navi(void)
{
    float mx0 = DOCK_W, mw = GFX_W - DOCK_W;
    int have_pos = have_disp;
    float lim_y = GFX_H - 26;

    nav_view.x = (int)mx0; nav_view.y = 0; nav_view.w = (int)mw;
    nav_view.h = GFX_H;                       /* the bottom bar is a fade over the map, not a strip */
    nav_view.mpp = nav_mpp / (float)cos(ui.pos_lat * 3.14159265 / 180);
    nav_view.tilt = nav_tilt;
    if (nav_follow && have_pos) {
        nav_view.cx = disp_x; nav_view.cy = disp_y;
        nav_view.heading = disp_h;
        /* CarPlay: with guidance the car sits in the middle of the free part right of the card */
        nav_view.fx = route.active && !route.arrived ? (10 + NAV_CARD_W + mw) / 2 : mw / 2;
        nav_view.fy = (route.active && !route.arrived ? GFX_H - 52 : GFX_H) * (0.6f + 0.2f * nav_tilt);   /* car above the bar */
    } else {
        if (nav_cx == 0) {
            if (have_pos) { nav_cx = disp_x; nav_cy = disp_y; }
            else map_center(&nav_cx, &nav_cy);                          /* no position yet: middle of the map */
        }
        nav_view.cx = nav_cx; nav_view.cy = nav_cy;
        nav_view.heading = 0;
        nav_view.fx = mw / 2; nav_view.fy = nav_view.h / 2.0f;
    }
    plat_phase("map draw");
    map_draw(&nav_view);
    plat_phase("draw");
    if (night_now()) {                       /* night: the map darker, the panels stay as they are */
        gfx_opacity(0.38f);
        gfx_fill_rect((int)mx0, 0, (int)mw, GFX_H, 0x000000);
        gfx_opacity(1);
    }
    if (have_pos && !map_covers(disp_x, disp_y)) {   /* driving outside the installed map */
        static int logged;
        const char *m = map_loaded() ? "Keine Karte f\xC3\xBCr diese Gegend installiert" : "Keine Karte installiert";
        float tw = gfx_text_width(FONT_SEMIBOLD, 13, m) + 28;
        gfx_round_rect(mx0 + (mw - tw) / 2, GFX_H / 2 - 18, tw, 36, 18, C_PANEL);
        text_center(FONT_SEMIBOLD, 13, mx0 + mw / 2, GFX_H / 2 - 9, C_WARN, m);
        if (!logged) { logged = 1; plat_log("map: position outside the map area (%s)", map_loaded() ? "map loaded" : "no map"); }
    }

    if (route.active) {                       /* destination flag */
        float sx, sy;
        if (map_to_screen(&nav_view, route.dest_x, route.dest_y, &sx, &sy) && sx > mx0 && sx < GFX_W && sy > 0 && sy < GFX_H) {
            float s = map_scale_at(&nav_view, sy);
            if (s < 0.5f) s = 0.5f;
            gfx_circle(sx, sy, 8 * s, C_TEXT);
            gfx_circle(sx, sy, 5 * s, C_RED);
        }
    }
    if (have_pos) {
        float sx, sy;
        const double *rxy;
        int rn = route.active && !route.on_route ? route_points(&rxy) : 0;
        if (rn > 1 && map_to_screen(&nav_view, disp_x, disp_y, &sx, &sy)) {
            /* away from the route (e.g. on a car park): dots from the car to where the route begins */
            float ex, ey;
            if (map_to_screen(&nav_view, rxy[0], rxy[1], &ex, &ey)) {
                float dx = ex - sx, dy = ey - sy, len = sqrtf(dx * dx + dy * dy), d;
                for (d = 14; d < len - 4; d += 11)
                    gfx_circle(sx + dx * d / len, sy + dy * d / len, 2.6f * map_scale_at(&nav_view, sy + dy * d / len), C_ACCENT);
            }
        }
        if (map_to_screen(&nav_view, disp_x, disp_y, &sx, &sy))
            car_arrow(sx, sy, disp_h - nav_view.heading, 1 - 0.25f * nav_view.tilt);
    }

    if (route.active && !route.arrived) {
        float cx = mx0 + 10, cw = NAV_CARD_W, by = GFX_H - 52, below;
        below = draw_man_card(cx, 10, cw) + 6;
        if (route.then_type != MAN_NONE) {      /* "dann" chip */
            gfx_opacity(NAV_PANEL_ALPHA);
            gfx_round_rect(cx, below, 86, 28, 12, C_PANEL);
            gfx_opacity(1);
            gfx_text(FONT_MEDIUM, 12, cx + 10, below + 7, C_MUTED, "dann");
            nav_arrow(route.then_type, 0, cx + 50, below + 4, 20, C_TEXT);
            below += 34;
        }
        if (nav_traffic >= 0 && below < by - 70) {   /* traffic on the way (ESP32) */
            char t[96];
            const esp_traffic_t *m = &esp.trf[nav_traffic];
            if (m->delay_min > 0) sprintf(t, "%d min Verz\xC3\xB6gerung \xC2\xB7 %s", m->delay_min, m->road);
            else sprintf(t, "%s \xC2\xB7 %s", m->road, m->text);
            gfx_opacity(NAV_PANEL_ALPHA);
            gfx_round_rect(cx, below, cw, 28, 12, C_PANEL);
            gfx_opacity(1);
            gfx_circle(cx + 14, below + 14, 3.5f, 0xE8B45C);
            gfx_text_fit(FONT_REGULAR, 12, cx + 26, below + 7, cw - 36, 0xC7C9CD, t);
            below += 34;
        }
        /* bottom bar: minutes, km, arrival, destination */
        {
            int mins = (route.left_s + 30) / 60, ah, am = nav_arrival_minute();
            char m[16], km[16], arr[24];
            {   /* no solid strip: the map fades into dark towards the bottom edge */
                int j, fade = 70;
                for (j = 0; j < fade; j++) {
                    float t = (float)j / (fade - 1);
                    gfx_opacity(0.9f * t * t * (3 - 2 * t));
                    gfx_fill_rect((int)mx0, (int)(GFX_H - fade + j), (int)mw, 1, 0x0B0C0E);
                }
                gfx_opacity(1);
            }
            region(mx0, by, mw, 52, ID_NAV_BAR);
            if (mins >= 60) sprintf(m, "%d:%02d", mins / 60, mins % 60); else sprintf(m, "%d", mins);
            ah = am / 60 % 24; am %= 60;
            format_distance(km, route.left_m);
            sprintf(arr, "Ankunft %d:%02d", ah, am);
            {
                float x = mx0 + 16, w = gfx_text(FONT_BOLD, 22, x, by + 12, C_ACCENT, m);
                gfx_text(FONT_REGULAR, 12, x + w + 5, by + 21, 0x9A9DA3, mins >= 60 ? "h" : "min");
            }
            gfx_text(FONT_REGULAR, 12, mx0 + 120, by + 21, 0x9A9DA3, km);
            gfx_text(FONT_REGULAR, 12, mx0 + 190, by + 21, 0x9A9DA3, arr);
            if (mw - 312 - 96 > 40)   /* no room for the destination name next to the end button on 480 px */
                gfx_text_fit(FONT_MEDIUM, 12, mx0 + 300, by + 21, mw - 312 - 96, 0xC7C9CD, route.dest_name);
            /* visible "end" button; a second tap on the red one confirms, so a bump while driving cannot end it */
            pill_button(mx0 + mw - 92, by + 8, 84, 36, ID_NAV_BAR, C_CARD_HI, nav_end_open ? C_TEXT : 0xFF6B60, 0,
                        nav_end_open ? "Zur\xC3\xBC" "ck" : "Ende");
            if (nav_end_open) {                      /* the route menu: big buttons, one above the other */
                float bx = mx0 + (mw - 230) / 2;
                pill_button(bx, by - 150, 230, 44, ID_NAV_STOP, C_CARD_HI, C_TEXT, IC_PLUS, "Stopp einf\xC3\xBCgen");
                pill_button(bx, by - 100, 230, 44, ID_NAV_ALT, C_CARD_HI, C_TEXT, IC_NAVI, "Andere Route");
                pill_button(bx, by - 50, 230, 44, ID_NAV_END, C_RED, 0xFFFFFF, IC_HANGUP, "Navigation beenden");
            }
        }
        lim_y = GFX_H - 52 - 16;
    } else if (route.active && route.arrived) {
        gfx_round_rect(mx0 + 10, 10, 262, 72, 16, C_PANEL);
        nav_arrow(MAN_ARRIVE, 0, mx0 + 22, 26, 40, C_ACCENT);
        gfx_text(FONT_BOLD, 22, mx0 + 74, 20, C_TEXT, "Ziel erreicht");
        gfx_text_fit(FONT_REGULAR, 14, mx0 + 74, 50, 186, 0xC7C9CD, route.dest_name);
        pill_button(GFX_W - 120, GFX_H - 50, 108, 36, ID_NAV_END, C_CARD, C_TEXT, IC_CHECK, "Fertig");
        if (resume_dest.on) {
            char t[80];
            snprintf(t, sizeof t, "Weiter nach %s", stop_q_n ? stop_q[0].name : resume_dest.name);
            pill_button(mx0 + 10, GFX_H - 50, GFX_W - 140 - mx0, 36, ID_NAV_RESUME, C_ACCENT, C_ON_ACCENT, IC_NAVI, t);
        }
    } else {
        int down = pressed == ID_NAV_SEARCH;
        gfx_round_rect(mx0 + 12, 12, 200, 36, 18, down ? C_CARD_HI : C_PANEL);
        icon_c(IC_SEARCH, mx0 + 24, 21, 18, 2.2f, C_MUTED);
        gfx_text(FONT_MEDIUM, 15, mx0 + 50, 21, C_TEXT_2, "Wohin?");
        region(mx0 + 12, 12, 200, 36, ID_NAV_SEARCH);
        {
            float y = 54;
            int sug = dr_suggest(ui.hour);
            if (route.failed) {
                gfx_round_rect(mx0 + 12, y, 200, 28, 12, C_PANEL);
                gfx_text(FONT_REGULAR, 12, mx0 + 24, y + 7, C_WARN, "Keine Route gefunden");
                y += 34;
            }
            if (sug >= 0 && !route.calculating) {           /* where this hour usually goes: one tap */
                gfx_round_rect(mx0 + 12, y, 200, 32, 16, pressed == ID_NAV_SUGGEST ? C_CARD_HI : C_PANEL);
                icon_c(dr_places[sug].fav ? IC_PERSON : IC_CLOCK, mx0 + 24, y + 7, 18, 2.0f, C_ACCENT);
                gfx_text_fit(FONT_MEDIUM, 14, mx0 + 50, y + 8, 150, C_TEXT, dr_places[sug].name);
                region(mx0 + 12, y, 200, 32, ID_NAV_SUGGEST);
                y += 38;
            }
            nav_hints(mx0 + 12, y, 220, GFX_H - 60);
        }
        if (!have_pos) {
            gfx_round_rect(mx0 + 12, GFX_H - 44, 180, 32, 12, C_PANEL);
            gfx_text(FONT_REGULAR, 12, mx0 + 24, GFX_H - 35, C_MUTED, "Warte auf GPS\xE2\x80\xA6");
        }
    }
    if (!(route.active && route.arrived)) draw_hazard_card();
    if (route.active && !route.arrived && nav_follow && map_now_ms() >= nav_ctrl_until) {
        float hb = hazard_card_bottom();       /* hints top right, under the warning card, above the car */
        float hx = mx0 + 10 + NAV_CARD_W + 8, hy = hb > 0 ? hb + 6 : 10;
        if (junction_due() && hy + 118 <= 200) hy += draw_junction(hx, hy, GFX_W - 10 - hx);
        nav_hints(hx, hy, GFX_W - 10 - hx, 134);
    }
    /* speed limit and own speed, bottom left (CarPlay style) */
    if (have_pos && !(route.active && route.arrived)) {
        int lim = nav_limit();
        int kmh = ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh;
        float x = mx0 + 30;
        if (lim || ui.now_ms < lim_pick_until) {
            if (lim) limit_sign(x, lim_y - 4, 19, lim);
            else { gfx_circle(x, lim_y - 4, 19, C_PANEL); text_center(FONT_BOLD, 14, x, lim_y - 12, C_MUTED, "?"); }
            if (lim_fix_find() >= 0) gfx_circle(x + 15, lim_y - 19, 4.5f, C_ACCENT);   /* own value */
            region(x - 24, lim_y - 30, 48, 52, ID_LIM_SIGN);
            x += 44;
        } else region(x - 24, lim_y - 30, 48, 52, ID_LIM_SIGN);
        if (ui.now_ms < lim_pick_until) {        /* which limit is right here? */
            int k;
            float px = mx0 + 8, py = lim_y - 82, pw = 8 * 42 + 6;
            gfx_opacity(0.95f);
            gfx_round_rect(px, py, pw, 54, 14, C_PANEL);
            gfx_opacity(1);
            for (k = 0; k < 8; k++) {
                float cx = px + 24 + k * 42, cy = py + 27;
                if (lim_choices[k]) limit_sign(cx, cy, 18, lim_choices[k]);
                else { gfx_circle(cx, cy, 18, C_CARD_HI); text_center(FONT_SEMIBOLD, 10, cx, cy - 7, C_TEXT, "Karte"); }
                region(cx - 21, py, 42, 54, ID_LIM0 + k);
            }
        }
        if (ui.car.speed_valid || est_kmh > 0) {
            char t[16];
            int over = !settings.speed_warn_off && (dr_hint.speeding || (lim && lim != 255 && kmh > lim + 3));
            sprintf(t, "%d", kmh);
            gfx_circle(x, lim_y - 4, 20.5f, 0x0B0C0E);
            gfx_circle(x, lim_y - 4, 19, over ? 0x5A1A1C : C_PANEL);
            text_center(FONT_BOLD, 16, x, lim_y - 17, over ? 0xFF6B6B : C_TEXT, t);
            text_center(FONT_MEDIUM, 8, x, lim_y + 3, C_MUTED, "km/h");
            x += 26;
        }
        if (dr_hint.cold) {                       /* engine still cold: go easy */
            gfx_opacity(NAV_PANEL_ALPHA);
            gfx_round_rect(x, lim_y - 16, 92, 24, 12, C_PANEL);
            gfx_opacity(1);
            gfx_circle(x + 12, lim_y - 4, 4, 0x7CC4FF);
            gfx_text(FONT_MEDIUM, 11, x + 22, lim_y - 11, 0xC7C9CD, "Motor kalt");
            x += 98;
        }
        if (!settings.eco_off && dr_eco.live >= 0 && ui.car.speed_valid) {   /* fuel-saving: how the last half minute went */
            char e[16];
            sprintf(e, "Eco %d", dr_eco.live);
            gfx_opacity(NAV_PANEL_ALPHA);
            gfx_round_rect(x, lim_y - 16, 66, 24, 12, C_PANEL);
            gfx_opacity(1);
            gfx_circle(x + 12, lim_y - 4, 4, eco_color(dr_eco.live));
            gfx_text(FONT_MEDIUM, 11, x + 22, lim_y - 11, 0xC7C9CD, e);
        }
    }
    if (ui.diagnostics) {                 /* drawing time of the map, for tuning on the unit */
        char t[24];
        sprintf(t, "%u ms", map_last_draw_ms());
        gfx_round_rect(GFX_W - 64, 6, 58, 20, 10, C_PANEL);
        gfx_text(FONT_MEDIUM, 11, GFX_W - 56, 9, C_WARN, t);
        gfx_round_rect(GFX_W - 200, 236, 194, 18, 9, C_PANEL);
        gfx_text(FONT_MEDIUM, 10, GFX_W - 194, 238, C_WARN, map_draw_stats());
    }
    /* zoom, 3D and back-to-the-car buttons, right edge: only after a tap on the map (for
     * NAV_CTRL_MS), or while the map is moved away from the car */
    if ((!nav_follow || map_now_ms() < nav_ctrl_until) && ui.now_ms >= lim_pick_until) {
        float bx = GFX_W - 34, top = 66, hb = hazard_card_bottom();
        if (hb + 29 > top) top = hb + 29 > 96 ? 96 : hb + 29;     /* below the warning card */
        map_button(bx, top, ID_NAV_ZOOM_IN, IC_PLUS, NULL);
        map_button(bx, top + 54, ID_NAV_ZOOM_OUT, 0, "\xE2\x88\x92");
        if (nav_follow && have_pos) map_button(bx, top + 108, ID_NAV_3D, 0, nav_3d ? "2D" : "3D");
        else map_button(bx, top + 108, ID_NAV_CENTER, IC_NAVI, NULL);
    }
    if (route.active && !route.arrived && ui.now_ms < keep_until && !alt_offer.open)   /* after a detour */
        pill_button(mx0 + (mw - 220) / 2, GFX_H - 52 - 50, 220, 42, ID_NAV_KEEP, C_CARD_HI, C_TEXT, IC_CHEVRON_L, "Alte Route behalten");
    if (alt_offer.open && route.active && !route.arrived) {       /* another way: time against the current one */
        float w = 300, h = 150, x = mx0 + (mw - w) / 2, y = 40;
        int d = (alt_offer.secs - route.left_s) / 60, mins = (alt_offer.secs + 30) / 60;
        char t[64], km[16];
        gfx_opacity(0.96f);
        gfx_round_rect(x, y, w, h, 18, C_PANEL);
        gfx_opacity(1);
        gfx_text(FONT_BOLD, 18, x + 18, y + 14, C_TEXT, "Andere Route");
        format_distance(km, alt_offer.m);
        if (mins >= 60) snprintf(t, sizeof t, "%d:%02d h \xC2\xB7 %s", mins / 60, mins % 60, km);
        else snprintf(t, sizeof t, "%d min \xC2\xB7 %s", mins, km);
        gfx_text(FONT_SEMIBOLD, 15, x + 18, y + 42, C_TEXT_2, t);
        if (d > 0) snprintf(t, sizeof t, "%d min langsamer als jetzt", d);
        else if (d < 0) snprintf(t, sizeof t, "%d min schneller als jetzt", -d);
        else snprintf(t, sizeof t, "gleich schnell, anderer Weg");
        gfx_text(FONT_MEDIUM, 13, x + 18, y + 66, d > 0 ? C_WARN : C_OK, t);
        pill_button(x + 14, y + h - 56, (w - 40) / 2, 44, ID_ALT_KEEP, C_TRACK, C_TEXT, 0, "Behalten");
        pill_button(x + 26 + (w - 40) / 2, y + h - 56, (w - 40) / 2, 44, ID_ALT_TAKE, C_ACCENT, C_ON_ACCENT, IC_NAVI, "Nehmen");
    }
    draw_calculating();
}

/* wanted zoom while following: farther out when fast, close in before a turn in town */
static float nav_auto_mpp(int kmh)
{
    float m = kmh < 20 ? 1.5f : kmh < 40 ? 1.9f : kmh < 60 ? 2.4f : kmh < 90 ? 3.4f : kmh < 115 ? 4.4f : 5.4f;
    if (route.active && !route.motorway && route.next_m < 250 && m > 1.7f) m = 1.7f;
    return m;
}

/* ---- spoken guidance (voice.h): per manoeuvre one early prompt with the distance, one "now" */

static const char *man_voice_id(int type, int exit)
{
    static char b[12];
    switch (type) {
    case MAN_LEFT: return "left";
    case MAN_RIGHT: return "right";
    case MAN_SLIGHT_LEFT: return "slight_left";
    case MAN_SLIGHT_RIGHT: return "slight_right";
    case MAN_SHARP_LEFT: return "sharp_left";
    case MAN_SHARP_RIGHT: return "sharp_right";
    case MAN_KEEP_LEFT: return "keep_left";
    case MAN_KEEP_RIGHT: return "keep_right";
    case MAN_EXIT_LEFT: return "exit_left";
    case MAN_EXIT_RIGHT: return "exit_right";
    case MAN_UTURN: return "uturn";
    case MAN_ARRIVE: return "arrive";
    case MAN_ROUNDABOUT: sprintf(b, "round%d", exit < 1 ? 1 : exit > 6 ? 6 : exit); return b;
    default: return NULL;                      /* straight on: nothing to say */
    }
}

static int voice_man = -1, voice_stage, voice_now;        /* manoeuvre, next early prompt of its list, "now" said */
static int voice_reroutes, voice_arrived;
static unsigned voice_started_ms, voice_said_ms;

/* Early prompts in stages, then "now". Motorway exits: 2 km, 1 km, 500 m and "now" at the 300 m
 * beacon - there used to be one early prompt and "now" 4 s before the ramp, which at 120 km/h left
 * nothing in between (log 2026-12-15: 2 km, then 76 s of silence) and came too late to change lane.
 * All distances count from a position that is about a second old, plus the time the voice needs. */
static void nav_voice(int kmh)
{
    static const int steps[] = { 100, 200, 300, 400, 500, 800, 1000, 2000 };
    static const char *const names[] = { "100m", "200m", "300m", "400m", "500m", "800m", "1km", "2km" };
    static const int st_motorway[] = { 2000, 1000, 500, 0 }, st_fork[] = { 1000, 500, 0 }, st_fast[] = { 1000, 400, 0 },
                     st_road[] = { 800, 300, 0 }, st_town[] = { 300, 0 }, st_arrive[] = { 500, 0 };
    const int *st;
    const char *id;
    int m = route.next_m, t = route.next_type, now_m, k, mps10 = kmh * 100 / 36, ramp, exit, due = 0;
    unsigned now = map_now_ms();
    char b[32];
    if (!settings.voice_on || !voice_available() || phone_in_call()) return;
    if (!route.active || route.calculating) return;
    if (route.arrived) {
        if (!voice_arrived) { voice_arrived = 1; if (resume_dest.on && voice_have("stop_reached")) voice_say("stop_reached", 1); else voice_say_any("arrive", 1); }
        return;
    }
    voice_arrived = 0;
    if (route.reroutes != voice_reroutes) { voice_reroutes = route.reroutes; voice_man = -1; }
    if (!route.on_route) return;
    if (route.man_index != voice_man) { voice_man = route.man_index; voice_stage = voice_now = 0; }
    id = man_voice_id(t, route.next_exit);
    if (!id) return;
    exit = t == MAN_EXIT_LEFT || t == MAN_EXIT_RIGHT;
    ramp = exit || (route.motorway && (t == MAN_KEEP_LEFT || t == MAN_KEEP_RIGHT));
    st = t == MAN_ARRIVE ? st_arrive : exit ? st_motorway : ramp ? st_fork : kmh >= 85 ? st_fast : kmh >= 60 ? st_road : st_town;
    /* "now": 9 s ahead of a ramp (300 m at 120), else 6 s (50 km/h: 83 m, 100 km/h: 167 m) */
    now_m = mps10 * (ramp ? 9 : 6) / 10;
    if (now_m < (exit ? 200 : ramp ? 150 : 45)) now_m = exit ? 200 : ramp ? 150 : 45;
    if (now_m > 350) now_m = 350;
    if (!voice_now && m <= now_m) {
        voice_now = 1;
        sprintf(b, "now_%s", id);
        if (t != MAN_ARRIVE) {
            const char *then = route.then_type != MAN_NONE && route.then_type != MAN_ARRIVE ? man_voice_id(route.then_type, 0) : NULL;
            char tb[32];
            voice_say(b, 1); voice_said_ms = now;
            if (then && strncmp(then, "round", 5)) { sprintf(tb, "then_%s", then); if (voice_have(tb)) voice_say(tb, 0); }
        } else if (dest_side()) voice_say(dest_side() == 1 ? "arrive_left" : "arrive_right", 1);
        return;
    }
    if (voice_now) return;
    /* the furthest stage not said yet that is reached; a list that changed with the speed starts
     * at what still lies ahead. 2 s early: that is when the spoken distance is right. */
    for (k = 0; st[k]; k++)
        if (m <= st[k] + mps10 * 2 / 10 && 5000 - st[k] > voice_stage) due = st[k];
    if (!due) return;
    if (m < now_m + mps10 * 5 / 10) return;              /* "now" follows right away */
    if (voice_stage && now - voice_said_ms < 8000) return;
    voice_stage = 5000 - due;                            /* grows as the stages come nearer */
    for (k = 7; k > 0 && steps[k] > m + mps10 / 10; k--) ;
    if (k < 7 && steps[k + 1] - m < m - steps[k]) k++;       /* the nearer of the two round numbers */
    sprintf(b, "%s_%s", names[k], id);
    voice_say(b, 1);
    voice_said_ms = now;
}

/* ---- hazards ahead: fixed speed cameras (switch in the settings, off by default) and the ESP32's
 * traffic messages. ESP kinds: 1 jam, 2 roadworks, 3 accident, 4 danger, 5 object on the road,
 * 6 wrong-way driver, 7 ice / weather, 8 mobile speed camera, 9 end of a jam, 10 road closed, 11 broken-down vehicle. */
typedef struct { int active, kind, dist_m, maxspeed; double lat, lon; char text[64]; } hazard_t;
static hazard_t hazard;                       /* the nearest one ahead, shown as a card */
#define HZ_CAMERA 100
int ui_kmh(void);

/* without a route: only what lies on the road the car is on, ahead of it (map_ahead) - not whatever is near */
static int hz_free_m(double lat, double lon, int near_m)
{
    double x, y;
    map_geo_to_merc(lat, lon, &x, &y);
    return map_ahead(x, y, near_m);
}
static int trf_free_m(const esp_traffic_t *t)
{
    int a = hz_free_m(t->lat, t->lon, 30), b;
    if (a < 0 || (t->lat2 == t->lat && t->lon2 == t->lon)) return a;
    b = hz_free_m(t->lat2, t->lon2, 30);
    return b > a ? a : -1;                       /* the other carriageway, or a side street */
}

static const char *hazard_title(int kind)
{
    switch (kind) {
    case HZ_CAMERA: case 8: return "Blitzer";
    case 1: return "Stau";
    case 2: return "Baustelle";
    case 3: return "Unfall";
    case 4: return "Gefahrenstelle";
    case 5: return "Gegenst\xC3\xA4nde auf der Fahrbahn";
    case 6: return "Falschfahrer";
    case 7: return "Gl\xC3\xA4tte";
    case 9: return "Stauende";
    case 10: return "Stra\xC3\x9F" "e gesperrt";
    case 11: return "Pannenfahrzeug";
    default: return "Achtung";
    }
}

/* a spoken remark that can wait: not during a call, not over another prompt, only if it was recorded */
static void hint_say(const char *id)
{
    if (settings.voice_on && !phone_in_call() && !voice_busy() && voice_have(id)) voice_say(id, 0);
}

static const char *hazard_voice(int kind)
{
    switch (kind) {
    case 1: return "traffic_jam";
    case 2: return "construction";
    case 3: return "accident";
    case 4: return "danger";
    case 5: return "obstacle";
    case 6: return "wrong_way";
    case 7: return "weather";
    case 9: return "traffic_jam_end";
    case 10: return voice_have("closed") ? "closed" : "danger";
    case 11: return voice_have("breakdown") ? "breakdown" : "danger";
    default: return "danger";
    }
}

/* spoken in two stages: fast roads 2000 and 1000 m, in town 1000 and 300 m; each once per message */
static int hz_fast;                          /* kept between 60 and 75 km/h, so the stages do not jump */
static void hazard_speak(const hazard_t *h)
{
    static struct { double lat, lon; int last; } said[32];
    static int said_at;
    static const int dist[] = { 200, 300, 500, 800, 1000, 2000 };
    static const char *const clip[] = { "d_200m", "d_300m", "d_500m", "d_800m", "d_1km", "d_2km" };
    int far_st = hz_fast ? 2000 : 1000, near_st = hz_fast ? 1000 : 300, early = ui_kmh() * 2 * 10 / 36, due = 0, k, at, best = 0, cam = h->kind == HZ_CAMERA || h->kind == 8;
    char id[16];
    if (!settings.voice_on || phone_in_call() || voice_busy()) return;       /* a turn is being said: next time */
    if (h->dist_m <= near_st + early) due = near_st; else if (h->dist_m <= far_st + early) due = far_st;
    if (!due) return;
    for (at = 0; at < 32; at++) if (said[at].lat == h->lat && said[at].lon == h->lon) break;
    if (at == 32) { at = said_at; said_at = (said_at + 1) % 32; said[at].lat = h->lat; said[at].lon = h->lon; said[at].last = 1 << 30; }
    if (due >= said[at].last) return;
    said[at].last = due;
    for (k = 1; k < 6; k++) if (abs(dist[k] - h->dist_m) < abs(dist[best] - h->dist_m)) best = k;
    if (h->dist_m >= 150 && abs(dist[best] - h->dist_m) * 100 <= dist[best] * 22 && voice_have(clip[best])) voice_say(clip[best], 0);
    sprintf(id, "cam_%d", h->maxspeed);
    if (cam) voice_say(due == near_st && h->maxspeed && voice_have(id) ? id : h->kind == 8 && voice_have("cam_mobile") ? "cam_mobile" : "cam_now", 0);
    else voice_say(hazard_voice(h->kind), 0);
    plat_log("hazard: kind %d said at %d m%s", h->kind, h->dist_m, route.active ? " (route)" : "");
}

static int nav_hazards(void)
{
    hazard_t best, h;
    double x, y;
    int k, n, was = hazard.active, old_d = hazard.dist_m, on = route.active && route.on_route, kmh = ui_kmh(), lim, limit;
    memset(&best, 0, sizeof best);
    best.dist_m = 1 << 30;
    if (!ui.pos_valid) { hazard.active = 0; return was; }
    {   /* only on a real drive: 15 km/h for 8 s; off again after a minute of standing */
        static unsigned fast_since, slow_since;
        static int driving;
        unsigned now = ui.now_ms;
        if (kmh >= 15) { slow_since = 0; if (!fast_since) fast_since = now | 1; if (now - fast_since > 8000) driving = 1; }
        else { fast_since = 0; if (kmh < 5) { if (!slow_since) slow_since = now | 1; if (now - slow_since > 60000) driving = 0; } }
        if (!driving) { hazard.active = 0; return was; }
    }
    lim = nav_limit();
    if (kmh >= 75 || (route.active && route.motorway) || (lim >= 100 && kmh >= 50)) hz_fast = 1; else if (kmh < 60) hz_fast = 0;
    limit = hz_fast ? 2100 : 1100;
    if (!on) { map_geo_to_merc(ui.pos_lat, ui.pos_lon, &x, &y); map_ahead_update(x, y, nav_course, kmh); }
    if (settings.cam_warn && cam_count()) {
        camera_t c[32];
        n = cam_near(ui.pos_lat, ui.pos_lon, limit, c, 32);
        for (k = 0; k < n; k++) {
            if (on) { map_geo_to_merc(c[k].lat, c[k].lon, &x, &y); h.dist_m = route_ahead(x, y, 30); }
            else h.dist_m = hz_free_m(c[k].lat, c[k].lon, 30);
            if (h.dist_m < 0 || h.dist_m > limit) continue;
            h.active = 1; h.kind = HZ_CAMERA; h.maxspeed = c[k].maxspeed; h.lat = c[k].lat; h.lon = c[k].lon; h.text[0] = 0;
            hazard_speak(&h);
            if (h.dist_m < best.dist_m) best = h;
        }
    }
    for (k = 0; k < esp.trf_count; k++) {
        const esp_traffic_t *t = &esp.trf[k];
        if (t->kind == 8 && !settings.cam_warn) continue;
        h.dist_m = on ? trf_route_m(t) : trf_free_m(t);
        if (h.dist_m < 0 || h.dist_m > limit) continue;
        h.active = 1; h.kind = t->kind; h.maxspeed = t->kind == 8 ? t->delay_min : 0; h.lat = t->lat; h.lon = t->lon;
        snprintf(h.text, sizeof h.text, "%s%s%s", t->road, t->road[0] && t->text[0] ? " \xC2\xB7 " : "", t->text);
        hazard_speak(&h);
        if (h.dist_m < best.dist_m) best = h;
    }
    if (!best.active) { hazard.active = 0; return was; }
    hazard = best;
    return !was || old_d / 10 != best.dist_m / 10;
}

static float hazard_card_top(void)
{
    return bt.available && phone_in_call() && call_hidden ? 56 : 10;   /* below the call pill */
}

static float hazard_card_bottom(void)          /* 0 when no card is shown */
{
    if (!hazard.active || (route.active && route.arrived)) return 0;
    return hazard_card_top() + (hazard.text[0] ? 66 : 56);
}

/* the card: top right, next to the manoeuvre card */
static void draw_hazard_card(void)
{
    float w = GFX_W - DOCK_W - NAV_CARD_W - 28, h = hazard.text[0] ? 66 : 56, x = GFX_W - w - 8, y = hazard_card_top();
    int cam = hazard.kind == HZ_CAMERA || hazard.kind == 8, near = hazard.dist_m < 300;
    uint32_t col = cam ? C_RED : 0xE8A33C;
    char d[24];
    if (!hazard.active) return;
    gfx_round_rect(x, y, w, h, 16, near ? 0x3A1C1C : C_PANEL);
    gfx_circle(x + 24, y + 28, 15, col);
    if (cam) {                                 /* a small camera */
        gfx_round_rect(x + 16, y + 23, 16, 11, 2.5f, 0xFFFFFF);
        gfx_circle(x + 24, y + 28.5f, 3.2f, col);
        gfx_round_rect(x + 19, y + 20.5f, 6, 3.5f, 1.2f, 0xFFFFFF);
    } else {                                   /* a warning sign */
        gfx_text(FONT_BOLD, 20, x + 20, y + 15, 0xFFFFFF, "!");
    }
    if (hazard.dist_m >= 1000) sprintf(d, "%d,%d km", hazard.dist_m / 1000, hazard.dist_m % 1000 / 100);
    else sprintf(d, "%d m", hazard.dist_m < 50 ? hazard.dist_m : hazard.dist_m / 10 * 10);
    {
        int lim = cam && hazard.maxspeed > 0 && hazard.maxspeed < 200;
        float tw = w - 50 - (lim ? 32 : 0);
        gfx_text_fit(FONT_SEMIBOLD, 13, x + 46, y + 9, tw, 0xC7C9CD, hazard_title(hazard.kind));
        gfx_text_fit(FONT_BOLD, hazard.dist_m >= 1000 ? 17 : 19, x + 46, y + 27, tw, C_TEXT, d);
        if (lim) {                             /* speed limit roundel */
            char l[8];
            float cx = x + w - 20, cy = y + 28;
            sprintf(l, "%d", hazard.maxspeed);
            gfx_keep(1);                       /* a real sign: same by day and night */
            gfx_circle(cx, cy, 14, C_RED);
            gfx_circle(cx, cy, 10.5f, 0xFFFFFF);
            text_center(FONT_BOLD, hazard.maxspeed >= 100 ? 9 : 11, cx, cy - (hazard.maxspeed >= 100 ? 6 : 7), 0x111111, l);
            gfx_keep(0);
        }
    }
    if (hazard.text[0]) gfx_text_fit(FONT_REGULAR, 11, x + 12, y + 49, w - 22, C_MUTED, hazard.text);
}

/* home screen: a small map around the car (no buttons; a tap opens the navi) */
int ui_kmh(void);
static void dash_map(float x, float y, float w, float h)
{
    map_view_t v;
    memset(&v, 0, sizeof v);
    region(x, y, w, h, ID_TILE_NAVI);
    if (!map_loaded()) {
        gfx_round_rect(x, y, w, h, 16, C_CARD);
        app_icon(IC_NAVI, A_NAVI, x + w / 2 - 28, y + h / 2 - 50, 56, pressed == ID_TILE_NAVI);
        text_center(FONT_SEMIBOLD, 14, x + w / 2, y + h / 2 + 16, C_TEXT, "Navi");
        text_center(FONT_REGULAR, 12, x + w / 2, y + h / 2 + 36, C_MUTED, "Keine Karte installiert");
        return;
    }
    v.x = (int)x; v.y = (int)y; v.w = (int)w; v.h = (int)h;
    v.mpp = 2.2f / (float)cos(ui.pos_lat * 3.14159265 / 180);
    v.tilt = have_disp ? 1 : 0;               /* 3D like the navi, looking ahead over the car */
    if (have_disp) { v.cx = disp_x; v.cy = disp_y; v.heading = disp_h; }
    else { map_center(&v.cx, &v.cy); v.heading = 0; }
    v.fx = w / 2; v.fy = have_disp ? h * 0.72f : h * 0.5f;
    map_draw(&v);
    if (night_now()) { gfx_opacity(0.38f); gfx_fill_rect((int)x, (int)y, (int)w, (int)h, 0x000000); gfx_opacity(1); }
    if (have_disp) car_arrow(x + v.fx, y + v.fy, 0, 0.75f);   /* the car, as in the navi */
    {   /* round corners: the background colour over the four corner bits */
        int k, j, r = 14;
        color_t g = gfx_th(C_GROUND);
        gfx_keep(1);
        for (k = 0; k < 4; k++) {
            float cx = k & 1 ? x + w - r : x + r, cy = k & 2 ? y + h - r : y + r;
            for (j = 0; j < r; j++) {
                float dy = r - j - 0.5f, half = (float)sqrt(r * r - dy * dy), cut = r - half;
                int yy = (int)(k & 2 ? cy + r - 1 - j : cy - r + j);
                if (cut <= 0) continue;
                gfx_fill_rect((int)(k & 1 ? cx + half : cx - r), yy, (int)(cut + 0.99f), 1, g);
            }
        }
        gfx_keep(0);
    }
    {   /* bottom left: what is allowed and what is driven */
        int lim = have_disp ? nav_limit() : 0, v = ui_kmh(), over = lim > 0 && lim < 255 && v > lim + 3;
        float px = x + 8, py = y + h - 56, pw = lim > 0 ? 122 : 78, tx = lim > 0 ? px + 82 : px + pw / 2;
        char t[8];
        gfx_opacity(NAV_PANEL_ALPHA);
        gfx_round_rect(px, py, pw, 48, 16, C_PANEL);
        gfx_opacity(1);
        if (lim > 0) limit_sign(px + 25, py + 24, 19, lim);
        sprintf(t, "%d", v);
        text_center(FONT_BOLD, 24, tx, py + 5, over ? C_RED : C_TEXT, t);
        text_center(FONT_MEDIUM, 10, tx, py + 32, C_TEXT_2, "km/h");
    }
}

/* top right: the next step while guiding, else up to three favourites */
static void dash_next(float x, float y, float w, float h)
{
    char b[64];
    if (route.active && !route.arrived) {
        card(x, y, w, h, ID_TILE_NAVI);
        nav_arrow(route.next_type, route.next_exit, x + 10, y + (h - 34) / 2, 34, C_ACCENT);
        format_distance(b, route.next_m);
        gfx_text_fit(FONT_BOLD, 20, x + 52, y + h / 2 - 22, w - 60, C_TEXT, b);
        gfx_text_fit(FONT_MEDIUM, 12, x + 52, y + h / 2 + 4, w - 60, C_TEXT_2,
                     route.next_street[0] ? route.next_street : man_text(route.next_type));
        return;
    }
    gfx_round_rect(x, y, w, h, 16, C_CARD);
    {
        int idx[DR_PLACES], n = dr_places_order(idx, DR_PLACES), k, shown = 0, pick[3];
        for (k = 0; k < n && shown < 3; k++) if (dr_places[idx[k]].fav) pick[shown++] = idx[k];
        for (k = 0; k < n && shown < 3; k++) if (!dr_places[idx[k]].fav) pick[shown++] = idx[k];
        if (!shown) {
            region(x, y, w, h, ID_TILE_NAVI);
            icon_c(IC_SEARCH, x + 14, y + h / 2 - 9, 18, 2.2f, C_TEXT);
            gfx_text(FONT_SEMIBOLD, 14, x + 40, y + h / 2 - 9, C_TEXT, "Wohin?");
            return;
        }
        for (k = 0; k < shown; k++) {
            const dr_place_t *p = &dr_places[pick[k]];
            float cw = w / shown, cx = x + cw * k + cw / 2;
            int id = ID_PLACE0 + pick[k];
            if (pressed == id) gfx_round_rect(x + cw * k + 3, y + 3, cw - 6, h - 6, 12, C_CARD_HI);
            gfx_circle(cx, y + 26, 16, p->fav ? A_NAVI : C_TRACK);
            icon_c(p->fav ? IC_HOME : IC_CLOCK, cx - 9, y + 17, 18, 2.0f, 0xFFFFFF);
            text_center_fit(FONT_SEMIBOLD, 11, cx, y + 48, cw - 6, C_TEXT, p->name);
            region(x + cw * k, y, cw, h, id);
        }
    }
}

/* bottom right: arrival while guiding, else the weather (or the outside temperature, or the time) */
static void dash_info(float x, float y, float w, float h)
{
    char b[64];
    const car_t *c = &ui.car;
    float tx = x + 14;
    if (route.active && !route.arrived) {
        int mins = (route.left_s + 30) / 60, am = nav_arrival_minute();
        card(x, y, w, h, ID_TILE_NAVI);
        sprintf(b, "%d:%02d", am / 60 % 24, am % 60);
        gfx_text(FONT_BOLD, 20, tx, y + h / 2 - 22, C_TEXT, b);
        gfx_text(FONT_MEDIUM, 11, tx, y + h / 2 + 4, C_MUTED, "Ankunft");
        if (mins >= 60) sprintf(b, "%d:%02d h", mins / 60, mins % 60); else sprintf(b, "%d min", mins);
        text_right(FONT_BOLD, 16, x + w - 14, y + h / 2 - 19, C_ACCENT, b);
        format_distance(b, route.left_m);
        text_right(FONT_MEDIUM, 11, x + w - 14, y + h / 2 + 4, C_MUTED, b);
        return;
    }
    card(x, y, w, h, ID_CARD_CAR);
    if (esp.wx_valid) {
        tenths(b, esp.wx_temp_tenths); strcat(b, "\xC2\xB0");
        gfx_text(FONT_BOLD, 24, tx, y + h / 2 - 24, C_TEXT, b);
        gfx_text_fit(FONT_MEDIUM, 12, tx, y + h / 2 + 6, w - 28, C_TEXT_2, esp.wx_text[0] ? esp.wx_text : "Wetter");
    } else if ((c->docked && c->outside_valid) || ui.temp_text[0]) {
        if (c->docked && c->outside_valid) { tenths(b, c->outside_tenths); strcat(b, "\xC2\xB0"); }
        else copy_str(b, sizeof b, ui.temp_text);
        gfx_text_fit(FONT_BOLD, 24, tx, y + h / 2 - 24, w - 28, C_TEXT, b);
        if (c->docked && c->now_valid) sprintf(b, "Drau\xC3\x9F" "en \xC2\xB7 %d km Reichweite", c->range_km); else strcpy(b, "Drau\xC3\x9F" "en");
        gfx_text_fit(FONT_MEDIUM, 12, tx, y + h / 2 + 6, w - 28, C_MUTED, b);
    } else {
        sprintf(b, "%d:%02d", ui.hour, ui.minute);
        gfx_text(FONT_BOLD, 24, tx, y + h / 2 - 24, C_TEXT, b);
        gfx_text_fit(FONT_MEDIUM, 12, tx, y + h / 2 + 6, w - 28, C_MUTED, c->docked ? "Im Auto" : "Nicht im Auto");
    }
}

static void nav_reroute(double x, double y, int kmh, unsigned now);
static void nav_around(double x, double y, int kmh, unsigned now);
static void nav_learned_save(int force);
/* The position, steadied: from the last one the car's speed and the receiver's course say where it must be now; the new
 * fix is mixed with that. A jump that the speed does not allow is left out (three in a row: it was right after all), and
 * while the car stands the position stays. Metres and shares are chosen, not measured on a drive. */
static int gps_course_ok(void);
static void gps_steady(double *x, double *y, unsigned now)
{
    static double lx, ly;
    static unsigned last;
    static int have, odd;
    double k = cos(ui.pos_lat * 3.14159265 / 180), dt = (now - last) / 1000.0, px, py, ex, ey, off, v;
    int moving = ui.car.speed_valid ? ui.car.speed_tenths >= 10 : ui.pos_kmh >= 2;
    last = now;
    if (!ui.pos_motion) { have = 0; return; }
    if (!have || dt > 3 || dt <= 0 || k < 0.1) { have = 1; odd = 0; lx = *x; ly = *y; return; }
    ex = (*x - lx) * k; ey = (*y - ly) * k; off = sqrt(ex * ex + ey * ey);
    if (!moving) {
        if (off < 25 || ++odd < 4) { if (off < 25) odd = 0; *x = lx; *y = ly; return; }
        odd = 0; lx = *x; ly = *y; return;
    }
    if (!gps_course_ok()) { odd = 0; lx = *x; ly = *y; return; }
    v = (ui.car.speed_valid ? ui.car.speed_tenths / 10.0 : ui.pos_kmh) / 3.6 * dt / k;
    px = lx + v * sin(ui.pos_course * 3.14159265 / 180); py = ly + v * cos(ui.pos_course * 3.14159265 / 180);
    ex = (*x - px) * k; ey = (*y - py) * k; off = sqrt(ex * ex + ey * ey);
    if (off > 30 && ++odd < 4) { *x = lx = px; *y = ly = py; return; }
    if (off > 30) { plat_log("gps: position moved by %d m", (int)off); odd = 0; lx = *x; ly = *y; return; }
    odd = 0;
    *x = lx = px + (*x - px) * 0.4; *y = ly = py + (*y - py) * 0.4;
}

static int map_on_screen(void) { return screen == SCREEN_NAVI || screen == SCREEN_DASH; }   /* the home screen has a map too */
static int kmh_now(void) { return ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh; }

/* called by the platform: twice a second always, and every ~100 ms while ui_wants_frames() */
/* The receiver measures speed and course itself (Doppler): right at once in a bend and steady, where the line between two
 * positions lags behind and jumps. Below 6 km/h its course is noise. Should it contradict the positions at speed five
 * times in a row (or send a constant), it is not used until it agrees again. */
static int gps_course_bad;
static int gps_course_ok(void)
{
    return ui.pos_motion && gps_course_bad < 5 && ui.pos_kmh >= 6 && ui.pos_course >= 0 && ui.pos_course <= 360;
}
static void gps_course_check(float by_points)
{
    float d;
    int was = gps_course_bad >= 5;
    if (!ui.pos_motion || ui.pos_kmh < 20 || ui.pos_course < 0) return;
    d = (float)fabs(angle_diff(by_points, ui.pos_course));
    if (d > 60) { if (gps_course_bad < 8) gps_course_bad++; }
    else if (gps_course_bad > 0) gps_course_bad--;
    if (was != (gps_course_bad >= 5)) plat_log("gps: own course %s (%d against %d degrees)", was ? "used again" : "not used", (int)ui.pos_course, (int)by_points);
}

/* 0 = nothing new, 2 = only the map moved (ui_draw_map() will do), odd = draw everything */
static int nav_frame(void)
{
    unsigned now = map_now_ms();
    int changed = 0;
    static int ctrl_shown;
    static double drawn_x, drawn_y;
    static float drawn_h;
    if (!own_nav()) return 0;
    if (ctrl_shown != (now < nav_ctrl_until)) { ctrl_shown = now < nav_ctrl_until; changed = 1; }   /* buttons hide */
    if (ui.pos_valid && ui.pos_ms != last_pos_seen) {         /* a new fix */
        double x, y, raw_x, raw_y;
        float h = to_h;
        last_pos_seen = ui.pos_ms;
        if (tunnel_on) { tunnel_on = 0; plat_log("nav: GPS back after %d m without", tunnel_m); if (tunnel_said) hint_say("gps_back"); tunnel_said = 0; }
        nav_position(&x, &y);
        raw_x = x; raw_y = y;                  /* the check of the receiver's course needs the positions as they came */
        gps_steady(&x, &y, now);
        map_snap_course(gps_course_ok() && ui.pos_kmh >= 15 ? ui.pos_course : -1);
        if (have_disp) {                                       /* own speed estimate, when the car sends none */
            double dx = x - fix_x, dy = y - fix_y, m = sqrt(dx * dx + dy * dy) * cos(ui.pos_lat * 3.14159265 / 180);
            unsigned dt = now - last_fix_ms;
            if (ui.pos_motion) est_kmh = (int)(ui.pos_kmh + 0.5f);
            else if (dt > 200 && dt < 5000) est_kmh = (int)(m / (dt / 1000.0) * 3.6 + 0.5);
            dx = raw_x - course_x; dy = raw_y - course_y; m = sqrt(dx * dx + dy * dy) * cos(ui.pos_lat * 3.14159265 / 180);
            if (m > 200) { course_x = raw_x; course_y = raw_y; }     /* a gap: start again */
            else if (m > 10) {                                /* 10 m apart: steadier than from fix to fix */
                float by_points = (float)(atan2(dx, dy) * 180 / 3.14159265);
                if (by_points < 0) by_points += 360;
                course_x = raw_x; course_y = raw_y;
                gps_course_check(by_points);
                if (!gps_course_ok() && !(ui.pos_motion && ui.pos_kmh < 2)) {   /* standing: the positions only wander */
                    nav_course = by_points;
                    if (!route.active || !route.on_route) h = nav_course;
                }
            }
            if (gps_course_ok()) {
                nav_course = ui.pos_course >= 360 ? 0 : ui.pos_course;
                if (!route.active || !route.on_route) h = nav_course;
            }
        } else { course_x = raw_x; course_y = raw_y; }
        if (route.active) {
            int tr;
            int kmh = ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh;
            changed |= route_update(x, y, kmh, nav_course, &h);
            route_learn(now);
            {   /* rush hour on working days: towns slower first, motorways a little (assumed values, see docs/architecture.md) */
                int m = ui.hour * 60 + ui.minute, wd = ui.weekday >= 1 && ui.weekday <= 5, f[3] = { 1000, 1000, 1000 };
                if (wd && ((m >= 420 && m < 525) || (m >= 960 && m < 1110))) { f[0] = 1060; f[1] = 1080; f[2] = 1180; }
                route_rush_set(f);
            }
            nav_learned_save(route.arrived);
            nav_reroute(x, y, kmh, now);
            tr = nav_find_traffic();
            if (tr != nav_traffic) { nav_traffic = tr; changed = 1; }
            nav_voice(kmh);
            if (route.active && route.on_route) { x = route.snap_x; y = route.snap_y; }   /* the car sits on the route */
            else map_snap_road(x, y, 25, &x, &y);
        } else {
            nav_free_limit = map_maxspeed_near(x, y);
            map_snap_road(x, y, 25, &x, &y);                    /* GPS is often 5-15 m off: onto the road */
        }
        if (h < 0) h += 360;
        changed |= nav_hazards();
        nav_around(x, y, kmh_now(), now);
        if (!have_disp) { disp_x = x; disp_y = y; disp_h = h; have_disp = 1; }
        from_x = disp_x; from_y = disp_y; from_h = disp_h;
        if (ui.pos_motion && route.active && route.on_route && !route.arrived && kmh_now() >= 10) {
            double xy[2];                  /* the picture glides for a second: aim where the car will be then, not where it was */
            if (route_sample((int)(kmh_now() / 3.6 * 0.8), 1, xy, 1) == 1) { x = xy[0]; y = xy[1]; }
        }
        fix_x = x; fix_y = y; to_h = h;
        anim_t0 = now;
#ifdef PREVIEW
        anim_dur = 0;
#else
        anim_dur = last_fix_ms ? (now - last_fix_ms < 300 ? 300 : now - last_fix_ms > 1500 ? 1500 : now - last_fix_ms) : 0;
#endif
        last_fix_ms = now;
        nav_heading = h;
        changed = 1;
    }
    else if (route.active && route.on_route && !route.arrived && have_disp && last_fix_ms && now - last_fix_ms > 2500 &&
             ui.car.speed_valid && ui.car.speed_tenths >= 150 && tunnel_m < 8000) {
        /* no GPS for 2.5 s (tunnel, deep valley) but the car says it moves: on along the route with its speed */
        int kmh = ui.car.speed_tenths / 10, step;
        double xy[2];
        if (!tunnel_on) { tunnel_on = 1; tunnel_m = 0; tunnel_ms = last_fix_ms; plat_log("nav: no GPS, moving on with the car's speed"); changed = 1; }
        if (!tunnel_said && now - tunnel_ms > 12000) { tunnel_said = 1; hint_say("gps_lost"); }     /* not for a short underpass */
        step = (int)(kmh / 3.6 * (now - tunnel_ms) / 1000.0);
        if (step >= 5 && route_sample(step, step, xy, 1) == 1) {
            float h = to_h;
            unsigned dt = now - tunnel_ms;
            (void)dt;
            tunnel_ms = now;
            tunnel_m += step;
            changed |= route_update(xy[0], xy[1], kmh, nav_course, &h);
            if (route.on_route) { xy[0] = route.snap_x; xy[1] = route.snap_y; }
            nav_voice(kmh);
            if (h < 0) h += 360;
            from_x = disp_x; from_y = disp_y; from_h = disp_h;
            fix_x = xy[0]; fix_y = xy[1]; to_h = h;
            anim_t0 = now;
#ifdef PREVIEW
            anim_dur = 0;
#else
            anim_dur = dt > 1500 ? 1500 : dt;
#endif
            nav_heading = h;
            changed = 1;
        }
    }
    nav_animating = 0;
    if (changed) changed = 1;
    if (have_disp) {
        float u = anim_dur ? (float)(now - anim_t0) / anim_dur : 1;
        double ox = disp_x, oy = disp_y;
        float oh = disp_h;
        if (u > 1) u = 1;
        disp_x = from_x + (fix_x - from_x) * u;
        disp_y = from_y + (fix_y - from_y) * u;
        disp_h = from_h + angle_diff(from_h, to_h) * u;
        if (disp_h < 0) disp_h += 360;
        if (disp_h >= 360) disp_h -= 360;
        (void)ox; (void)oy; (void)oh;
        {   /* a step nobody can see (under half a pixel, 0.2 degrees) is not worth a picture */
            float turn = angle_diff(drawn_h, disp_h), px = nav_mpp > 0.1f ? nav_mpp : 0.1f;
            if (turn < 0) turn = -turn;
            if (fabs(disp_x - drawn_x) + fabs(disp_y - drawn_y) > 0.5 * px || turn > 0.2f || (u >= 1 && (disp_x != ox || disp_y != oy || disp_h != oh))) {
                changed |= 2;
                drawn_x = disp_x; drawn_y = disp_y; drawn_h = disp_h;
            }
        }
        if (u < 1) nav_animating = 1;
    }
    {   /* auto zoom and the tilt ease towards their targets */
        float tz = nav_auto_mpp(ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh);
        float tt = nav_3d && nav_follow && have_disp ? 1.0f : 0.0f;
#ifdef PREVIEW
        float ease = 1;
#else
        float ease = 0.3f;
#endif
        if (!nav_manual_zoom && nav_follow && fabsf(tz - nav_mpp) > 0.01f) {
            nav_mpp += (tz - nav_mpp) * ease;
            if (fabsf(tz - nav_mpp) > 0.01f) nav_animating = 1;
            changed |= 2;
        }
        if (fabsf(tt - nav_tilt) > 0.005f) {
            nav_tilt += (tt - nav_tilt) * (ease < 1 ? 0.35f : 1);
            if (fabsf(tt - nav_tilt) <= 0.005f) nav_tilt = tt;
            else nav_animating = 1;
            changed |= 2;
        }
    }
    if (map_incomplete()) { changed |= 2; nav_animating = 1; }          /* the rest of the new map tiles */
    return map_on_screen() ? changed : 0;
}

static int nav_tick(void) { return nav_frame(); }

int ui_kmh(void) { return ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh; }
int ui_course(void) { return nav_course < 0 ? -1 : (int)nav_course; }       /* direction of travel, -1 unknown */

int ui_wants_frames(void)
{
    /* while moving keep the frames going between fixes, so the next one starts without a wait */
    if (siri_active() || kar_wants_frames()) return 1;
    return map_on_screen() && own_nav() && !shell.standby_running &&
           (nav_animating || tunnel_on || (est_kmh > 2 && map_now_ms() - last_fix_ms < 2500));
}
int ui_frame(void) { return nav_frame() | (siri_active() || kar_frame() ? 1 : 0); }
#ifdef NAV_TEST
void nav_test_glide(double m, float turn) { disp_x += m; disp_y += m / 2; disp_h += turn; if (disp_h >= 360) disp_h -= 360; }
#endif

static void nav_zoom(int in)
{
    nav_mpp = in ? nav_mpp / 1.5f : nav_mpp * 1.5f;
    if (nav_mpp < 0.8f) nav_mpp = 0.8f;
    if (nav_mpp > 14) nav_mpp = 14;
    nav_manual_zoom = 1;
}

/* routes are computed on a worker thread, the first one and those on the way; nav_route_finish runs
 * on the window thread after it. One at a time: a new destination makes a running one give up. */
typedef struct { double fx, fy, dx, dy; float course; int reroute; char name[64]; } route_job_t;      /* reroute 2: around a closure or delay, 3: another way to offer, 4: a look ahead (morning question), not driven */
static int nav_avoid_list(route_avoid_t *a);
static volatile int route_job_done, route_job_rc;
static volatile unsigned route_job_ms;
static route_job_t route_job, route_next;
static int route_job_busy, route_next_set;
static unsigned reroute_ms, reroute_wait;        /* the last one started, and the pause after it */
static int reroute_fits = 1;                     /* the car has been on the route since */
static void route_worker(void *unused)
{
    unsigned t0 = map_now_ms();
    (void)unused;
    route_job_rc = route_compute(route_job.fx, route_job.fy, route_job.course, route_job.dx, route_job.dy, route_job.name);
    route_job_ms = map_now_ms() - t0;
    map_thread_done();
    route_job_done = 1;
}
static void nav_route_finish(void);

static int route_job_start(const route_job_t *j)
{
    if (route_job_busy) { route_next = *j; route_next_set = 1; route_abort(1); return 0; }
    route_job = *j;
    { route_avoid_t a[ROUTE_AVOID_MAX]; route_avoid_set(a, nav_avoid_list(a)); }
    route_opts_set((settings.avoid_motorway ? ROUTE_NO_MOTORWAY : 0) | (settings.eco_route ? ROUTE_ECO : 0) |
                   (j->reroute == 3 ? ROUTE_ALT : 0));
    route_abort(0);
    route_job_done = 0;
    route_job_busy = 1;
    if (plat_thread(route_worker, NULL) != 0) { route_job_busy = 0; return -1; }
    if (route_job_done) nav_route_finish();                  /* preview: ran right away */
    return 0;
}

#ifdef PREVIEW
static int preview_left;                     /* picture of the card without a search */
void preview_calc(int left) { preview_left = left; route_job_busy = left > 0; copy_str(route_job.name, sizeof route_job.name, "Vegesack Bahnhof"); }
#endif
/* while a route is calculated: how far, and about how long still. A new route while driving (the old one stays in use)
 * only gets a small note, and only when it takes a while. */
static int calc_shown;                       /* permille drawn last: the bar never goes back */
static void draw_calculating(void)
{
    int left, p = map_route_progress(&left), full = route.calculating;
    float w = full ? 280 : 200, h = full ? 148 : 34, x = DOCK_W + (GFX_W - DOCK_W - w) / 2, y = full ? (GFX_H - h) / 2 : GFX_H - 52 - h - 8;
    char t[48];
#ifdef PREVIEW
    if (preview_left) { left = preview_left; p = 380; }
#endif
    if (!route_job_busy || (!full && (!route.active || map_now_ms() - reroute_ms < 2000))) { calc_shown = 0; return; }
    if (p < calc_shown) p = calc_shown;
    calc_shown = p;
    if (left < 0) strcpy(t, "dauert etwas l\xC3\xA4nger\xE2\x80\xA6");
    else if (left < 4) strcpy(t, "gleich fertig");
    else if (left < 60) sprintf(t, "noch etwa %d s", left < 20 ? left : (left + 4) / 5 * 5);
    else sprintf(t, "noch etwa %d:%02d min", (left + 5) / 10 * 10 / 60, (left + 5) / 10 * 10 % 60);
    gfx_opacity(full ? 0.96f : NAV_PANEL_ALPHA);
    gfx_round_rect(x, y, w, h, full ? 18 : 12, C_PANEL);
    gfx_opacity(1);
    if (!full) {
        gfx_text_fit(FONT_MEDIUM, 12, x + 12, y + 6, w - 24, C_TEXT, "Neue Route wird berechnet");
        gfx_round_rect(x + 12, y + 25, w - 24, 4, 2, C_TRACK);
        gfx_round_rect(x + 12, y + 25, 4 + (w - 28) * p / 1000, 4, 2, C_ACCENT);
        return;
    }
    gfx_text_fit(FONT_BOLD, 17, x + 18, y + 14, w - 36, C_TEXT, "Route wird berechnet");
    gfx_text_fit(FONT_REGULAR, 13, x + 18, y + 38, w - 36, C_TEXT_2, route_next_set ? route_next.name : route_job.name);
    gfx_round_rect(x + 18, y + 64, w - 36, 8, 4, C_TRACK);
    gfx_round_rect(x + 18, y + 64, 8 + (w - 44) * p / 1000, 8, 4, C_ACCENT);
    gfx_text_fit(FONT_MEDIUM, 13, x + 18, y + 80, w - 36, C_MUTED, t);
    gfx_round_rect(x + 18, y + 104, w - 36, 32, 16, pressed == ID_NAV_CANCEL ? C_CARD_HI : C_TRACK);
    text_center(FONT_SEMIBOLD, 14, x + w / 2, y + 111, C_TEXT, "Abbrechen");
    region(x + 10, y + 98, w - 20, 44, ID_NAV_CANCEL);
}

/* left the route: a new one from here, without stopping anything. If it does not fit either (car
 * park, road missing in the map), the pauses get longer instead of calculating in a loop. */
static void nav_reroute(double x, double y, int kmh, unsigned now)
{
    route_job_t j;
    if (route.active && route.on_route && !route.off_route && !route_job_busy && now - reroute_ms > 5000) {
        reroute_fits = 1; reroute_wait = 0;
    }
    if (!route.active || route.calculating || !route.off_route || route.arrived || route_job_busy) return;
    if (now - reroute_ms < (reroute_wait > 4000 ? reroute_wait : 4000)) return;
    if (kmh < 4) return;                                     /* standing: nothing new to learn */
    memset(&j, 0, sizeof j);
    j.fx = x; j.fy = y; j.dx = route.dest_x; j.dy = route.dest_y; j.course = nav_course; j.reroute = 1;
    copy_str(j.name, sizeof j.name, route.dest_name);
    if (reroute_fits && settings.voice_on && !phone_in_call() && now - voice_started_ms > 15000) voice_say("recalc", 1);
    reroute_wait = reroute_fits ? 6000 : reroute_wait < 30000 ? reroute_wait * 2 : 60000;
    reroute_fits = 0;
    reroute_ms = now;
    plat_log("route: left, calculating a new one (%d km/h)", kmh);
    route_job_start(&j);
}

/* ---- around closed roads, jams and roadworks (ESP32 messages), without asking */

static int trf_cost(const esp_traffic_t *t)                  /* seconds it costs to drive through, 0 = nothing known */
{
    if (t->kind == 8) return 0;
    if (t->kind == 10) return 5400;                          /* closed: only if there is no other way at all */
    return t->delay_min > 0 ? t->delay_min * 60 : 0;         /* roadworks without a delay are no reason for a detour */
}

static int nav_avoid_list(route_avoid_t *a)
{
    int k, n = 0;
    for (k = 0; k < esp.trf_count && n < ROUTE_AVOID_MAX; k++) {
        const esp_traffic_t *t = &esp.trf[k];
        int s = trf_cost(t);
        if (s < 60) continue;
        map_geo_to_merc(t->lat, t->lon, &a[n].x, &a[n].y);
        map_geo_to_merc(t->lat2, t->lon2, &a[n].x2, &a[n].y2);
        a[n].length_m = t->length_m > 0 ? t->length_m : 150; a[n].closed = t->kind == 10; a[n].seconds = s;
        n++;
    }
    return n;
}

/* the worst of them on the route ahead: index in esp.trf or -1; *sum = all of them, changes when one comes or goes */
static int nav_blocker(unsigned *sum)
{
    int k, best = -1, worst = 119;
    *sum = 0;
    for (k = 0; k < esp.trf_count; k++) {
        const esp_traffic_t *t = &esp.trf[k];
        int s = trf_cost(t), m;
        if (s < 120 || (m = trf_route_m(t)) < 300) continue;
        *sum += (unsigned)(t->lat * 100000) * 31u + (unsigned)(t->lon * 100000) * 17u + (unsigned)(s / 300);
        if (s > worst) { worst = s; best = k; }
    }
    return best;
}

static unsigned around_sum, around_ms;
static char around_what[40];
static void nav_around(double x, double y, int kmh, unsigned now)
{
    static double sent_x, sent_y;
    static char sent_name[64];
    static int was_link, sent_re = -1;
    static unsigned look_ms;
    int link = esp_connected(ui.now_ms), b, fresh;
    unsigned sum;
    route_job_t j;
    if (!route.active || route.calculating || route.arrived) { sent_name[0] = 0; sent_re = -1; around_sum = 0; return; }
    /* the ESP32 learns the way ahead: a new route, every 8 km, after a new connection */
    fresh = strcmp(sent_name, route.dest_name) || sent_re != route.reroutes;
    {
        double dx = x - sent_x, dy = y - sent_y, m = sqrt(dx * dx + dy * dy) * cos(ui.pos_lat * 3.14159265 / 180);
        if (link && (fresh || !was_link || m > 8000)) {
            double p[2 * 28];
            int n = route_sample(0, 1500, p, 28), k;
            for (k = 0; k < n; k++) { double la, lo; map_merc_to_geo(p[2 * k], p[2 * k + 1], &la, &lo); p[2 * k] = la; p[2 * k + 1] = lo; }
            esp_send_route(p, n, strcmp(sent_name, route.dest_name) != 0 || !was_link);
            copy_str(sent_name, sizeof sent_name, route.dest_name);
            sent_re = route.reroutes; sent_x = x; sent_y = y;
        }
    }
    was_link = link;
    if (now - look_ms < 2000 || route_job_busy || route.off_route || !route.on_route) return;
    look_ms = now;
    b = nav_blocker(&sum);
    if (b < 0) { around_sum = 0; return; }
    if (sum == around_sum || (around_ms && now - around_ms < 60000)) return;         /* looked for a way around already */
    around_sum = sum; around_ms = now;
    copy_str(around_what, sizeof around_what, esp.trf[b].kind == 10 ? "Sperrung" : hazard_title(esp.trf[b].kind));
    memset(&j, 0, sizeof j);
    j.fx = x; j.fy = y; j.dx = route.dest_x; j.dy = route.dest_y; j.reroute = 2;
    j.course = kmh > 8 ? nav_course : -1;
    copy_str(j.name, sizeof j.name, route.dest_name);
    plat_log("route: kind %d ahead costs %d s, looking for a way around", esp.trf[b].kind, trf_cost(&esp.trf[b]));
    reroute_ms = now;
    route_job_start(&j);
}

static void nav_start_route(double lat, double lon, const char *name)
{
    route_job_t j;
    if (!ui.pos_valid) { plat_log("route: no GPS position"); ui_toast("Noch keine GPS-Position"); return; }
    memset(&j, 0, sizeof j);
    nav_position(&j.fx, &j.fy);
    map_geo_to_merc(lat, lon, &j.dx, &j.dy);
    j.course = (ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh) > 8 ? nav_course : -1;
    copy_str(j.name, sizeof j.name, name);
    route.calculating = 1;
    screen = SCREEN_NAVI;
    plat_log("route start");
    if (route_job_start(&j) != 0) { route.calculating = 0; ui_toast("Route: kein Thread"); }
}

/* another way to the same destination, offered next to the current one */
static void nav_alternative(void)
{
    route_job_t j;
    if (!route.active || route.arrived || route_job_busy) { ui_toast("Gerade nicht m\xC3\xB6glich"); return; }
    memset(&j, 0, sizeof j);
    nav_position(&j.fx, &j.fy);
    j.dx = route.dest_x; j.dy = route.dest_y; j.reroute = 3;
    j.course = (ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh) > 8 ? nav_course : -1;
    copy_str(j.name, sizeof j.name, route.dest_name);
    reroute_ms = map_now_ms();
    ui_toast("Suche eine andere Route\xE2\x80\xA6");
    route_job_start(&j);
}

static void alt_take(void)
{
    double x, y;
    alt_offer.open = 0;
    if (route_job_busy || route_adopt() != 0) { ui_toast("Nicht mehr aktuell"); return; }
    nav_position(&x, &y);
    route.reroutes++; voice_man = -1;
    route_update(x, y, 0, -1, &to_h);
    nav_traffic = nav_find_traffic();
    ui_toast("Andere Route \xC3\xBC" "bernommen");
    plat_log("route: other way taken");
}

static void nav_route_finish(void)
{
    int rc = route_job_rc, re = route_job.reroute;
    route_job_done = 0;
    route_job_busy = 0;
    if (route_next_set) {                                    /* another destination was chosen meanwhile */
        route_job_t j = route_next;
        route_next_set = 0;
        if (route_job_start(&j) != 0) { route.calculating = 0; ui_toast("Route: kein Thread"); }
        return;
    }
    if (re == 3) {                                           /* another way: offered, not taken yet */
        int s, m;
        if (rc == 0 && route.active && !route.arrived && route_pending(&s, &m) == 0 &&
            (abs(s - route.left_s) > 45 || abs(m - route.left_m) > 400)) {
            alt_offer.open = 1; alt_offer.secs = s; alt_offer.m = m; alt_offer.at = ui.now_ms;
            if (route.left_s - s > 60) hint_say("alt_faster");
            plat_log("route: another way %d s %d m (now %d s %d m)", s, m, route.left_s, route.left_m);
        } else { route_pending_drop(); ui_toast("Keine andere sinnvolle Route gefunden"); }
        return;
    }
    if (re && !route.active) return;                         /* ended meanwhile */
    if (!re && !route.calculating) return;
    if (rc == 0) rc = route_adopt();
    if (rc != 0) {
        plat_log("route failed: rc %d in %u ms, nodes %u", rc, route_job_ms, map_route_settled());
        if (re) return;                                      /* the old route stays, next try after the pause */
        route.calculating = 0; route.failed = 1; route.active = 0;
        ui_toast("Keine Route gefunden");
    } else {
        double x = route_job.fx, y = route_job.fy;
        if (re) { route.reroutes++; nav_position(&x, &y); }  /* the car drove on meanwhile */
        else { voice_reroutes = route.reroutes; voice_arrived = 0; voice_started_ms = map_now_ms(); reroute_fits = 1; reroute_wait = 0; }
        voice_man = -1;
        route_update(x, y, 0, -1, &to_h);                    /* heading-up right away */
        if (re == 2) {                                       /* did it help? */
            unsigned sum;
            int b = nav_blocker(&sum);
            if (b < 0) {
                char t[80];
                snprintf(t, sizeof t, "%s wird umfahren", around_what);
                ui_toast(t);
                keep_until = ui.now_ms + 25000;                  /* "Alte Route behalten" for a while */
                if (settings.voice_on && !phone_in_call()) voice_say("detour", 0);
            } else plat_log("route: no better way than through it");
            around_sum = sum;
        }
        if (!re) { from_h = disp_h = nav_heading = to_h; if (settings.voice_on) voice_say_any("start", 1); }
        {
            static unsigned last_miss;
            unsigned hits, miss;
            map_cache_stats(&hits, &miss);
            plat_log("route done: %s in %u ms, %d m, %d s, nodes %u, map pages loaded %u", re ? "new way" : "start", route_job_ms,
                     route.left_m, route.left_s, map_route_settled(), miss - last_miss);
            last_miss = miss;
        }
    }
    nav_traffic = nav_find_traffic();
    if (re) return;                                          /* leave the view as the driver has it */
    nav_follow = 1;
    nav_manual_zoom = 0;
    nav_end_open = 0;
    screen = SCREEN_NAVI;
}

/* the learned driving speed goes to the settings: at the end of a route and every 20 minutes */
static void nav_learned_save(int force)
{
    static unsigned last;
    int f[3], k, diff = 0;
    if (!force && map_now_ms() - last < 1200000) return;
    last = map_now_ms();
    route_factors_get(f);
    for (k = 0; k < 3; k++) if (f[k] - settings.eta[k] > 9 || settings.eta[k] - f[k] > 9) diff = 1;
    if (!diff) return;
    for (k = 0; k < 3; k++) settings.eta[k] = f[k];
    plat_log("eta: motorway %d, country %d, town %d (1000 = as assumed)", f[0], f[1], f[2]);
    platform_command(CMD_SAVE_SETTINGS);
}

#ifdef PREVIEW
void nav_test_route(double lat, double lon, const char *name) { nav_start_route(lat, lon, name); }
void nav_test_free(void) { route_clear(); settings.cam_warn = 1; }
int nav_test_hazard(int *kind, int *dist) { *kind = hazard.kind; *dist = hazard.dist_m; return hazard.active; }
#endif

/* ---------------------------------------------------------------- call view (full screen) */

static void draw_call(void)
{
    const char *name = bt.call_name[0] ? bt.call_name : bt.call_number[0] ? bt.call_number : "Unbekannt";
    char status[48];
    float cx = GFX_W / 2.0f;

    gfx_vgradient(0, 0, GFX_W, GFX_H, gfx_mix(C_GROUND, name_color(name), 0.30f), C_GROUND);

    /* minimise */
    {
        int down = pressed == ID_HIDE_CALL;
        gfx_round_rect(14, 12, 36, 36, 18, down ? C_CARD_HI : 0x1A1C20);
        icon_c(IC_CHEVRON_D, 23, 21, 18, 2.4f, C_TEXT);
        region(8, 6, 48, 48, ID_HIDE_CALL);
    }
    {
        char clock[8];
        sprintf(clock, "%d:%02d", ui.hour, ui.minute);
        text_right(FONT_SEMIBOLD, 14, GFX_W - 16, 20, C_TEXT_2, clock);
    }

    avatar(cx - 34, 26, 68, name);
    text_center_fit(FONT_BOLD, 24, cx, 102, GFX_W - 80, C_TEXT, name);
    if (bt_ringing()) strcpy(status, "Anruf kommt\xE2\x80\xA6");
    else if (bt.hfp == HFP_OUTGOING) strcpy(status, "W\xC3\xA4hlt\xE2\x80\xA6");
    else if (bt.call_start_ms) {
        format_mss(status, (int)((ui.now_ms - bt.call_start_ms) / 1000));
        if (bt.muted) strcat(status, " \xC2\xB7 stumm");
        if (bt.audio_on_phone) strcat(status, " \xC2\xB7 am Telefon");
    } else strcpy(status, "Verbunden");
    text_center(FONT_MEDIUM, 14, cx, 134, bt_ringing() ? C_OK : C_TEXT_2, status);
    if (bt.call_name[0] && bt.call_number[0])
        text_center(FONT_REGULAR, 12, cx, 154, C_MUTED, bt.call_number);

    if (bt_ringing()) {
        round_button(cx - 90, 216, 30, ID_REJECT, C_RED, 0xFFFFFF, IC_HANGUP, 28);
        round_button(cx + 90, 216, 30, ID_ANSWER, C_OK, 0xFFFFFF, IC_PHONE, 26);
        text_center(FONT_MEDIUM, 12, cx - 90, 250, C_TEXT_2, "Ablehnen");
        text_center(FONT_MEDIUM, 12, cx + 90, 250, C_TEXT_2, "Annehmen");
    } else {
        round_button(cx - 150, 212, 25, ID_MUTE, bt.muted ? C_TEXT : 0x2A2D33, bt.muted ? C_GROUND : C_TEXT, IC_MIC_OFF, 22);
        round_button(cx - 75, 212, 25, ID_KEYS, 0x2A2D33, C_TEXT, IC_KEYPAD, 22);
        round_button(cx + 75, 212, 25, ID_PRIVATE, bt.audio_on_phone ? C_TEXT : 0x2A2D33, bt.audio_on_phone ? C_GROUND : C_TEXT, IC_SPEAKER, 22);
        round_button(cx + 150, 212, 25, ID_HANGUP, C_RED, 0xFFFFFF, IC_HANGUP, 24);
        text_center(FONT_MEDIUM, 11, cx - 150, 243, C_TEXT_2, "Stumm");
        text_center(FONT_MEDIUM, 11, cx - 75, 243, C_TEXT_2, "Tasten");
        text_center(FONT_MEDIUM, 11, cx + 75, 243, C_TEXT_2, "Privat");
        text_center(FONT_MEDIUM, 11, cx + 150, 243, C_TEXT_2, "Beenden");
    }
}

static int call_keys_open;

/* a running call while the driver uses the other screens: a floating pill with name, time and hang-up;
 * a tap on the pill brings the full call screen back */
static void draw_call_pill(void)
{
    const char *name = bt.call_name[0] ? bt.call_name : bt.call_number[0] ? bt.call_number : "Unbekannt";
    float w = screen == SCREEN_NAVI ? 132 : 210, h = 40, x = GFX_W - w - 8, y = 6;
    int down = pressed == ID_DOCK_CALL;
    char status[32];
    if (bt.hfp == HFP_OUTGOING) strcpy(status, "W\xC3\xA4hlt\xE2\x80\xA6");
    else if (bt.call_start_ms) format_mss(status, (int)((ui.now_ms - bt.call_start_ms) / 1000));
    else strcpy(status, "Verbunden");
    if (bt.muted) strcat(status, " \xC2\xB7 stumm");
    gfx_round_rect(x - 1, y - 1, w + 2, h + 2, h / 2 + 1, 0x0B0C0E);           /* thin dark edge over the map */
    gfx_round_rect(x, y, w, h, h / 2, down ? C_OK_HI : C_OK);
    icon_c(IC_PHONE, x + 12, y + (h - 16) / 2, 16, 2.2f, 0xFFFFFF);
    if (w > 160) {
        gfx_text_fit(FONT_SEMIBOLD, 13, x + 36, y + 5, w - 36 - 44, 0xFFFFFF, name);
        gfx_text(FONT_MEDIUM, 11, x + 36, y + 22, 0xE6FFF0, status);
    } else
        gfx_text_fit(FONT_SEMIBOLD, 13, x + 36, y + (h - gfx_line_height(13)) / 2, w - 36 - 44, 0xFFFFFF, status);
    region(x, y, w - 42, h, ID_DOCK_CALL);
    /* hang up: red circle at the right end, its own touch area */
    {
        float cx = x + w - 20, cy = y + h / 2;
        gfx_circle(cx, cy, 16, pressed == ID_HANGUP ? darker(C_RED) : C_RED);
        icon_c(IC_HANGUP, cx - 9, cy - 9, 18, 2.2f, 0xFFFFFF);
        region(x + w - 44, y - 4, 48, h + 8, ID_HANGUP);
    }
}

static void draw_call_keys(void)
{
    gfx_vgradient(0, 0, GFX_W, GFX_H, 0x14161A, C_GROUND);
    {
        int down = pressed == ID_KEYS;
        gfx_round_rect(14, 12, 36, 36, 18, down ? C_CARD_HI : 0x1A1C20);
        icon_c(IC_CHEVRON_L, 23, 21, 18, 2.4f, C_TEXT);
        region(8, 6, 48, 48, ID_KEYS);
    }
    text_center_fit(FONT_SEMIBOLD, 20, 130, 60, 200, C_TEXT, dial[0] ? dial : "T\xC3\xB6ne senden");
    round_button(130, 200, 28, ID_HANGUP, C_RED, 0xFFFFFF, IC_HANGUP, 24);
    keypad(250, 12, 218, 248);
}

/* ---------------------------------------------------------------- car */

typedef struct { const char *label, *unit; char value[24]; } metric_t;

static void draw_metric(float x, float y, float w, float h, const metric_t *m)
{
    float vy = y + h - 12 - gfx_line_height(24), vw;
    gfx_round_rect(x, y, w, h, 14, C_CARD);
    gfx_text(FONT_MEDIUM, 12, x + 12, y + 10, C_MUTED, m->label);
    vw = gfx_text_fit(FONT_BOLD, 24, x + 12, vy, w - 24, m->value[0] ? C_TEXT : C_MUTED, m->value[0] ? m->value : "\xE2\x80\x93");
    if (m->value[0] && m->unit[0] && vw + 4 + gfx_text_width(FONT_MEDIUM, 12, m->unit) <= w - 24)
        gfx_text(FONT_MEDIUM, 12, x + 12 + vw + 4, vy + gfx_line_height(24) - gfx_line_height(12) - 3, C_MUTED, m->unit);
}

/* the trip log: one line per drive, newest first */
static void draw_trips(float top)
{
    float y = top, rh = 34;
    int k, km = 0, cents = 0;
    if (!dr_trip_count) {
        text_center(FONT_SEMIBOLD, 16, CX + CW / 2, top + 40, C_TEXT, "Noch keine Fahrten");
        text_center_fit(FONT_REGULAR, 13, CX + CW / 2, top + 66, CW - 20, C_MUTED,
                        "Jede Fahrt wird eingetragen, wenn die Z\xC3\xBCndung ausgeht.");
        return;
    }
    for (k = 0; k < dr_trip_count; k++) { km += dr_trips[k].km; cents += trip_cents(&dr_trips[k]); }
    {
        char t[80];
        int n = snprintf(t, sizeof t, "%d Fahrten \xC2\xB7 %d km", dr_trip_count, km);
        static const char *const kinds[3] = { "E10", "Super E5", "Diesel" };
        int known, milli = litre_milli(&known);
        if (cents) snprintf(t + n, sizeof t - n, " \xC2\xB7 ca. %d,%02d \xE2\x82\xAC", cents / 100, cents % 100);
        gfx_text_fit(FONT_SEMIBOLD, 13, CX + 4, y + 5, CW - 158, C_TEXT, t);
        snprintf(t, sizeof t, "%s \xC2\xB7 %s%d,%02d \xE2\x82\xAC/l", kinds[settings.fuel_kind], known ? "" : "ca. ", milli / 1000, milli % 1000 / 10);
        pill_button(CX + CW - 150, y, 150, 28, ID_TRIP_FUEL, C_CARD, C_TEXT_2, 0, t);   /* a tap: the other fuel */
        y += 34;
    }
    for (k = 0; k < dr_trip_count && y + rh <= GFX_H - 2; k++) {
        const dr_trip_t *t = &dr_trips[k];
        char a[32], b[24], c[24];
        gfx_round_rect(CX, y, CW, rh - 4, 10, C_CARD);
        if (!t->month) snprintf(a, sizeof a, "%d:%02d", t->hour, t->minute);       /* written before 2026-12-21: no date */
        else snprintf(a, sizeof a, "%d.%d. %d:%02d", t->day, t->month, t->hour, t->minute);
        gfx_text(FONT_MEDIUM, 13, CX + 10, y + 7, C_TEXT_2, a);
        snprintf(b, sizeof b, "%d km \xC2\xB7 %d min", t->km, t->minutes);
        gfx_text(FONT_SEMIBOLD, 13, CX + 96, y + 7, C_TEXT, b);
        snprintf(c, sizeof c, "%d,%d l/100", t->cons_tenths / 10, t->cons_tenths % 10);
        gfx_text(FONT_REGULAR, 13, CX + 200, y + 7, C_TEXT_2, c);
        if (t->eco >= 0) {                       /* fuel-saving score of the drive */
            snprintf(c, sizeof c, "%d", t->eco);
            gfx_circle(CX + 278, y + 15, 4, eco_color(t->eco));
            gfx_text(FONT_MEDIUM, 13, CX + 286, y + 7, C_TEXT_2, c);
        }
        if (trip_cents(t)) {
            snprintf(c, sizeof c, "%d,%02d \xE2\x82\xAC", trip_cents(t) / 100, trip_cents(t) % 100);
            text_right(FONT_SEMIBOLD, 13, CX + CW - 10, y + 7, C_TEXT, c);
        }
        y += rh;
    }
}

/* fuel-saving trainer: score of this drive, its three parts, gear and a tip */
static void eco_bar(float x, float y, float w, const char *label, int pct, const char *none, int bonus)
{
    char v[16];
    gfx_text(FONT_MEDIUM, 13, x, y, C_TEXT_2, label);
    if (pct < 0) { text_right(FONT_REGULAR, 12, x + w, y + 1, C_MUTED, none); pct = 0; }
    else { sprintf(v, "%d %%", pct); text_right(FONT_SEMIBOLD, 13, x + w, y, C_TEXT, v); }
    gfx_round_rect(x, y + 21, w, 8, 4, C_TRACK);
    if (pct > 0) gfx_round_rect(x, y + 21, w * (pct > 100 ? 100 : pct) / 100.0f, 8, 4, bonus ? ECO_GREEN : eco_color(pct));
}

static void draw_eco(float top)
{
    const car_t *c = &ui.car;
    float cx = CX + 70, cy = top + 64, r = 46, bx = CX + 150, bw = CW - 166, y = top + 4;
    int k;
    int s = dr_eco.score;
    char t[80];
    const char *tip;

    gfx_round_rect(CX, top, CW, GFX_H - top - 6, 16, C_CARD);
    /* the score ring */
    for (k = 0; k < 120; k++) {                  /* the ring: dots every 3 degrees, filled up to the score */
        float a = (-90 + k * 3) * 3.14159265f / 180;
        gfx_circle(cx + r * cosf(a), cy + r * sinf(a), 4.5f, s > 0 && k * 100 < s * 120 ? eco_color(s) : C_TRACK);
    }
    if (s >= 0) { sprintf(t, "%d", s); text_center(FONT_BOLD, 30, cx, cy - 23, C_TEXT, t); }
    else text_center(FONT_BOLD, 30, cx, cy - 23, C_MUTED, "\xE2\x80\x93");
    text_center(FONT_MEDIUM, 10, cx, cy + 12, C_MUTED, s >= 0 ? "von 100" : "ab 1 Min.");
    text_center(FONT_SEMIBOLD, 12, cx, cy + r + 9, C_TEXT_2, "Diese Fahrt");

    eco_bar(bx, y + 10, bw, "Schalten", dr_eco.shift_pct, "keine Daten", 0);
    eco_bar(bx, y + 52, bw, "Vorausschauend", dr_eco.moving_ms ? dr_eco.smooth_pct : -1, "noch nicht gefahren", 0);
    eco_bar(bx, y + 94, bw, "Rollen ohne Sprit", dr_eco.moving_ms ? dr_eco.coast_pct : -1, "noch nicht gefahren", 1);

    /* now: gear and consumption */
    y = top + 150;
    gfx_fill_rect((int)CX + 14, (int)y - 8, (int)CW - 28, 1, C_TRACK);
    t[0] = 0;
    if (c->gear_valid && c->gear > 0) {
        int n = sprintf(t, "%d. Gang", c->gear);
        if (c->gear_rec > c->gear) sprintf(t + n, " \xC2\xB7 besser %d. Gang", c->gear_rec);
    } else if (c->rpm_valid) sprintf(t, "%d U/min", c->rpm);
    if (t[0]) gfx_text(FONT_SEMIBOLD, 14, CX + 16, y, c->gear_valid && c->gear_rec > c->gear ? C_WARN : C_TEXT, t);
    if (c->now_valid && (c->cons_unit == 1 || c->cons_unit == 8)) {
        char v[16];
        tenths(v, c->consumption_now_tenths);
        sprintf(t, "Jetzt %s %s", v, c->cons_unit == 8 ? "l/h" : "l/100 km");
        text_right(FONT_SEMIBOLD, 14, CX + CW - 16, y, C_TEXT, t);
    }
    /* one tip: the weakest part */
    if (dr_eco.score < 0) tip = "Bewertet Schalten, Beschleunigen und Rollen.";
    else if (dr_eco.shift_pct >= 0 && dr_eco.shift_pct < dr_eco.smooth_pct && dr_eco.shift_pct < 85)
        tip = "Tipp: fr\xC3\xBCher hochschalten, niedrige Drehzahl spart am meisten.";
    else if (dr_eco.smooth_pct < 85) tip = "Tipp: vorausschauen, sanft beschleunigen, fr\xC3\xBCh vom Gas.";
    else if (dr_eco.coast_pct < 8) tip = "Tipp: vor Ampeln mit Gang rollen lassen \xE2\x80\x93 kostet 0 Liter.";
    else tip = "Sehr sparsam gefahren. Weiter so!";
    text_center_fit(FONT_REGULAR, 12, CX + CW / 2, y + 24, CW - 28, C_MUTED, tip);
}

static void draw_car(void)
{
    static const char *const pages[4] = { "Jetzt", "Seit Start", "Fahrten", "Sparen" };
    const car_t *c = &ui.car;
    float top, gap = 10, cw, ch;
    metric_t m[6];
    const char *warning = NULL;
    int k;

    gfx_text(FONT_BOLD, 21, CX, CY + 2, C_TEXT, "Auto");
    top = CY + 44;
    if (!c->docked) {
        float mid = top + (GFX_H - top) / 2 - 36;
        icon_c(IC_CAR, CX + CW / 2 - 20, mid - 50, 40, 1.6f, C_MUTED);
        text_center(FONT_BOLD, 20, CX + CW / 2, mid, C_TEXT, "Keine Fahrzeugdaten");
        text_center(FONT_REGULAR, 13, CX + CW / 2, mid + 30, C_MUTED, "Das Navi steckt nicht im Auto, oder");
        text_center(FONT_REGULAR, 13, CX + CW / 2, mid + 48, C_MUTED, "das Radio hat sich noch nicht gemeldet.");
        return;
    }
    segments(CX + CW - 320, CY, 320, 4, pages, car_page, ID_PAGE_NOW);
    if (car_page == 2) { draw_trips(top); return; }
    if (car_page == 3) { draw_eco(top); return; }

    if (c->doors_valid && c->doors)        warning = c->doors & 0x10 ? "Haube offen" : c->doors & 0x20 ? "Kofferraum offen" : "T\xC3\xBC" "r offen";
    else if (c->fuel_valid && c->low_fuel) warning = "Tank fast leer";
    if (warning) {
        float w = gfx_text_width(FONT_SEMIBOLD, 12, warning) + 20;
        float x = CX + gfx_text_width(FONT_BOLD, 21, "Auto") + 14;
        gfx_round_rect(x, CY + 3, w, 24, 12, C_WARN_BG);
        text_center(FONT_SEMIBOLD, 12, x + w / 2, CY + 3 + (24 - gfx_line_height(12)) / 2, C_WARN, warning);
    }

    cw = (CW - 2 * gap) / 3; ch = (GFX_H - CY - top - gap) / 2;
    memset(m, 0, sizeof m);
    if (car_page == 0) {
        m[0].label = "Tempo";      m[0].unit = "km/h";   if (c->speed_valid) sprintf(m[0].value, "%d", (c->speed_tenths + 5) / 10);
        m[1].label = "Drehzahl";   m[1].unit = "U/min";  if (c->rpm_valid) sprintf(m[1].value, "%d", c->rpm);
        m[2].label = "Verbrauch";  m[2].unit = "l/100";  if (c->now_valid) tenths(m[2].value, c->consumption_now_tenths);
        m[3].label = "Reichweite"; m[3].unit = "km";     if (c->now_valid) sprintf(m[3].value, "%d", c->range_km);
        m[4].label = "K\xC3\xBChlmittel"; m[4].unit = "\xC2\xB0" "C"; if (c->coolant_valid) sprintf(m[4].value, "%d", c->coolant_c);
        m[5].label = "\xC3\x96l";  m[5].unit = "\xC2\xB0" "C"; if (c->oil_valid) sprintf(m[5].value, "%d", c->oil_c);
    } else {
        m[0].label = "\xC3\x98 Verbrauch"; m[0].unit = "l/100"; if (c->trip_valid) tenths(m[0].value, c->consumption_avg_tenths);
        m[1].label = "Strecke";    m[1].unit = "km";     if (c->trip_valid) sprintf(m[1].value, "%d", c->trip_km);
        m[2].label = "Fahrzeit";   m[2].unit = "h";      if (c->trip_valid) sprintf(m[2].value, "%d:%02d", c->trip_min / 60, c->trip_min % 60);
        m[3].label = "\xC3\x98 Tempo"; m[3].unit = "km/h"; if (c->trip_valid) sprintf(m[3].value, "%d", c->trip_avg_speed);
        m[4].label = "Au\xC3\x9F" "en"; m[4].unit = "\xC2\xB0" "C"; if (c->outside_valid) tenths(m[4].value, c->outside_tenths);
        m[5].label = "Z\xC3\xBCndung"; m[5].unit = "";   if (c->ignition_valid) strcpy(m[5].value, c->ignition ? "an" : "aus");
    }
    for (k = 0; k < 6; k++)
        draw_metric(CX + (k % 3) * (cw + gap), top + (k / 3) * (ch + gap), cw, ch, &m[k]);
}

/* ---------------------------------------------------------------- Bluetooth devices */

static void draw_devices(void)
{
    float top = header("Bluetooth", 0), y = top, lx = CX, lw = CW, ly, lh, rh = 54;
    int first, k;

    /* connected phone */
    {
        float h = 70;
        int on = phone_connected();
        gfx_round_rect(CX, y, CW, h, 16, C_CARD);
        gfx_round_rect(CX + 14, y + 13, 44, 44, 12, on ? A_DEVICES : C_TRACK);
        icon_c(IC_PHONE, CX + 14 + 11, y + 13 + 11, 22, 2.2f, 0xFFFFFF);
        gfx_text_fit(FONT_BOLD, 17, CX + 70, y + 13, CW - 200, C_TEXT, phone_title());
        gfx_text_fit(FONT_REGULAR, 12, CX + 70, y + 38, CW - 200, on ? C_OK : C_MUTED, phone_status());
        if (on && bt.available) {
            char b[24];
            if (bt.battery >= 0) {
                float bx = CX + CW - 150, by = y + 20;
                gfx_round_rect(bx, by, 24, 12, 3, C_TRACK);
                gfx_round_rect(bx + 1.5f, by + 1.5f, 21 * bt.battery / 5.0f, 9, 2, bt.battery <= 1 ? C_RED : C_TEXT_2);
                gfx_fill_rect((int)bx + 24, (int)by + 4, 2, 4, C_TRACK);
            }
            if (bt.signal >= 0) {
                for (k = 0; k < 5; k++)
                    gfx_round_rect(CX + CW - 114 + k * 5, y + 32 - (k + 1) * 2.4f, 3, (k + 1) * 2.4f, 1, k < bt.signal ? C_TEXT_2 : C_TRACK);
                (void)b;
            }
            pill_button(CX + CW - 92, y + 17, 80, 36, ID_DISCONNECT, C_TRACK, C_TEXT, 0, "Trennen");
        }
        y += h + 10;
    }

    caps(FONT_SEMIBOLD, CX + 4, y, C_MUTED, "MEINE GER\xC3\x84TE", 0);
    pill_button(CX + CW - 150, y - 9, 150, 30, ID_PAIR_NEW, C_CARD, C_ACCENT, IC_PLUS, "Neues Ger\xC3\xA4t");
    y += 24;
    ly = y; lh = GFX_H - y;
    if (!bt.paired_count) {
        text_center(FONT_REGULAR, 13, CX + CW / 2, y + 30, C_MUTED,
                    bt.available ? "Noch kein Telefon gekoppelt." : "Bluetooth ist nicht bereit.");
        return;
    }
    first = list_begin(&list_devices, lx, ly, lw, lh, bt.paired_count, rh);
    for (k = first; k < bt.paired_count && k * rh - list_devices.scroll < lh; k++) {
        const bt_device_t *d = &bt.paired[k];
        float ry = ly + k * rh - list_devices.scroll;
        int id = ID_ROW + k;
        if (pressed == id) gfx_round_rect(lx, ry + 2, lw - 50, rh - 4, 10, C_CARD_HI);
        if (d->module) {   /* the ESP32: a data module, connected by the shell itself (espbt.h) */
            int up = espbt.connected && !strcmp(settings.esp_port, "bt");
            icon_c(IC_BT, lx + 10, ry + rh / 2 - 10, 20, 2.0f, up ? C_OK : C_MUTED);
            gfx_text_fit(FONT_SEMIBOLD, 15, lx + 42, ry + 9, lw - 150, C_TEXT, d->name);
            gfx_text_fit(FONT_REGULAR, 12, lx + 42, ry + 30, lw - 150, up ? C_OK : C_MUTED,
                         strcmp(settings.esp_port, "bt") ? "Datenmodul \xC2\xB7 in den Einstellungen einschalten"
                         : up ? "Datenmodul \xC2\xB7 verbunden" : "Datenmodul \xC2\xB7 verbindet sich selbst");
        } else {
        icon_c(IC_BT, lx + 10, ry + rh / 2 - 10, 20, 2.0f, d->connected ? C_ACCENT : C_MUTED);
        gfx_text_fit(FONT_SEMIBOLD, 15, lx + 42, ry + 9, lw - 150, C_TEXT, d->name);
        gfx_text_fit(FONT_REGULAR, 12, lx + 42, ry + 30, lw - 150, d->connected ? C_OK : C_MUTED,
                     d->connected ? (bt.a2dp ? "Verbunden \xC2\xB7 Telefon und Musik" : "Verbunden \xC2\xB7 Telefon")
                     : phone_connected() ? "Tippen: zu diesem Ger\xC3\xA4t wechseln" : "Tippen zum Verbinden");
        }
        /* the row first: the buttons drawn after it lie on top for the touch (the last region wins) */
        row_region(lx, ry, confirm_forget == k ? lw - 170 : lw - 50, rh, ly, lh, id);
        if (confirm_forget == k) {
            pill_button(lx + lw - 160, ry + 10, 96, 34, ID_FORGET_OK, C_RED, 0xFFFFFF, 0, "Entfernen");
            pill_button(lx + lw - 58, ry + 10, 52, 34, ID_FORGET_NO, C_TRACK, C_TEXT, 0, "Nein");
        } else {
            int down = pressed == ID_FORGET + k;
            gfx_circle(lx + lw - 26, ry + rh / 2, 17, down ? C_CARD_HI : C_CARD);
            icon_c(IC_TRASH, lx + lw - 35, ry + rh / 2 - 9, 18, 1.8f, C_MUTED);
            region(lx + lw - 48, ry + 4, 48, rh - 8, ID_FORGET + k);
        }
        if (k + 1 < bt.paired_count) separator(lx + 42, ry + rh - 1, lw - 42);
    }
    list_end(&list_devices, lx, ly, lw, lh);
}

static void draw_pair(void)
{
    float top = header("Neues Ger\xC3\xA4t", 1), y = top, lx = CX, lw = CW, ly, lh, rh = 50;
    int first, k;

    gfx_round_rect(CX, y, CW, 56, 14, C_CARD);
    gfx_text(FONT_SEMIBOLD, 14, CX + 14, y + 9, C_TEXT, "Sichtbar als \xE2\x80\x9E" "Car Phone\xE2\x80\x9C");
    gfx_text_fit(FONT_REGULAR, 12, CX + 14, y + 30, CW - 90, C_MUTED, "Am Telefon unter Bluetooth ausw\xC3\xA4hlen.");
    toggle(CX + CW - 60, y + 14, bt.visible);
    region(CX + CW - 70, y, 70, 56, ID_VISIBLE);
    y += 66;

    caps(FONT_SEMIBOLD, CX + 4, y, C_MUTED, bt.searching ? "SUCHE L\xC3\x84UFT\xE2\x80\xA6" : "GEFUNDENE GER\xC3\x84TE", 0);
    pill_button(CX + CW - 110, y - 9, 110, 30, ID_SEARCH, C_CARD, C_ACCENT, bt.searching ? 0 : IC_REFRESH, bt.searching ? "Stopp" : "Suchen");
    y += 24;
    ly = y; lh = GFX_H - y;
    if (!bt.found_count) {
        text_center(FONT_REGULAR, 13, CX + CW / 2, y + 26, C_MUTED,
                    bt.searching ? "Telefon sichtbar machen (Bluetooth-Einstellungen offen lassen)." : "Suchen tippen, oder vom Telefon aus koppeln.");
        return;
    }
    first = list_begin(&list_found, lx, ly, lw, lh, bt.found_count, rh);
    for (k = first; k < bt.found_count && k * rh - list_found.scroll < lh; k++) {
        float ry = ly + k * rh - list_found.scroll;
        int id = ID_ROW + k;
        if (pressed == id) gfx_round_rect(lx, ry + 2, lw, rh - 4, 10, C_CARD_HI);
        if (bt_found_is_module(k)) {
            icon_c(IC_BT, lx + 10, ry + rh / 2 - 9, 18, 2.0f, C_ACCENT);
            gfx_text_fit(FONT_SEMIBOLD, 15, lx + 40, ry + 7, lw - 120, C_TEXT, bt.found[k].name);
            gfx_text_fit(FONT_REGULAR, 12, lx + 40, ry + 27, lw - 120, C_ACCENT, "ESP32-Datenmodul");
        } else {
            icon_c(IC_PHONE, lx + 10, ry + rh / 2 - 9, 18, 2.0f, C_MUTED);
            gfx_text_fit(FONT_SEMIBOLD, 15, lx + 40, ry + (rh - gfx_line_height(15)) / 2, lw - 120, C_TEXT, bt.found[k].name);
        }
        text_right(FONT_SEMIBOLD, 13, lx + lw - 12, ry + (rh - gfx_line_height(13)) / 2, C_ACCENT, "Koppeln");
        if (k + 1 < bt.found_count) separator(lx + 40, ry + rh - 1, lw - 40);
        row_region(lx, ry, lw, rh, ly, lh, id);
    }
    list_end(&list_found, lx, ly, lw, lh);
}

static void draw_pair_dialog(void)
{
    float w = 340, h = 190, x = (GFX_W - w) / 2, y = (GFX_H - h) / 2;
    char line[96];
    int k;
    /* dim the screen behind */
    for (k = 0; k < GFX_W * GFX_H; k++) gfx_fb[k] = (gfx_fb[k] >> 2) & 0x3F3F3F;
    gfx_round_rect(x, y, w, h, 20, 0x1C1F24);
    text_center(FONT_BOLD, 18, x + w / 2, y + 18, C_TEXT, "Koppeln?");
    snprintf(line, sizeof line, "%s m\xC3\xB6" "chte sich verbinden.", bt.pair_name);
    text_center_fit(FONT_REGULAR, 13, x + w / 2, y + 46, w - 30, C_TEXT_2, line);
    if (bt.pair_request == 2 && bt.pair_code[0]) {
        gfx_tracking = 4;
        text_center(FONT_BOLD, 30, x + w / 2, y + 70, C_TEXT, bt.pair_code);
        gfx_tracking = 0;
        text_center(FONT_REGULAR, 12, x + w / 2, y + 110, C_MUTED, "Stimmt der Code am Telefon?");
    } else
        text_center(FONT_REGULAR, 13, x + w / 2, y + 84, C_MUTED, "PIN am Telefon: 0000");
    pill_button(x + 16, y + h - 56, (w - 44) / 2, 42, ID_PAIR_NO, C_TRACK, C_TEXT, 0, "Abbrechen");
    pill_button(x + 28 + (w - 44) / 2, y + h - 56, (w - 44) / 2, 42, ID_PAIR_OK, C_ACCENT, C_ON_ACCENT, 0, "Koppeln");
}

/* ---------------------------------------------------------------- shell overlays (shell mode) */

static void dim_screen(void)
{
    int k;
    for (k = 0; k < GFX_W * GFX_H; k++) gfx_fb[k] = (gfx_fb[k] >> 2) & 0x3F3F3F;
}

/* user-shell.md §5.1: ignition off -> 30 s countdown, then standby */
static void draw_standby(void)
{
    float w = 340, h = 196, x = (GFX_W - w) / 2, y = (GFX_H - h) / 2, total = shell.standby_why == SB_KEY ? KEY_COUNTDOWN_MS / 1000 : 30;
    char line[48];
    int left = shell_standby_seconds_left(), low = shell.standby_why == SB_BATTERY, key = shell.standby_why == SB_KEY;
    dim_screen();
    gfx_round_rect(x, y, w, h, 20, 0x1C1F24);
    text_center(FONT_BOLD, 18, x + w / 2, y + 18, low ? C_RED : C_TEXT,
                low ? "Akku fast leer" : shell.standby_why == SB_POWER_LOST ? "Kein Strom mehr" : "Standby");
    text_center_fit(FONT_REGULAR, 13, x + w / 2, y + 46, w - 30, C_TEXT_2,
                    low ? "Ladekabel anstecken, sonst geht das Ger\xC3\xA4t in den Standby."
                        : "Das Ger\xC3\xA4t geht gleich in den Standby.");
    if (left < 0) left = 0;
    snprintf(line, sizeof line, "%d", left);
    text_center(FONT_BOLD, 34, x + w / 2, y + 70, C_ACCENT, line);
    /* progress ring would be nicer; a bar keeps it cheap */
    gfx_round_rect(x + 40, y + 120, w - 80, 4, 2, C_TRACK);
    if (left) gfx_round_rect(x + 40, y + 120, (w - 80) * (left > total ? total : left) / total, 4, 2, C_ACCENT);
    if (key) {
        float b = (w - 48) / 3;
        pill_button(x + 12, y + h - 56, b, 42, ID_STANDBY_STAY, C_TRACK, C_TEXT, 0, "Zur\xC3\xBC" "ck");
        pill_button(x + 24 + b, y + h - 56, b, 42, ID_POWER_OFF, C_TRACK, C_RED, 0, "Aus");
        pill_button(x + 36 + 2 * b, y + h - 56, b, 42, ID_STANDBY_NOW, C_ACCENT, C_ON_ACCENT, 0, "Standby");
        return;
    }
    pill_button(x + 16, y + h - 56, (w - 44) / 2, 42, ID_STANDBY_STAY, C_TRACK, C_TEXT, 0, "Anlassen");
    pill_button(x + 28 + (w - 44) / 2, y + h - 56, (w - 44) / 2, 42, ID_STANDBY_NOW, C_ACCENT, C_ON_ACCENT, 0, "Standby");
}

/* A wrong tap must never call anyone (device log 2026-12-17): every call is asked first. */
static struct { int open; char name[64], number[40]; unsigned at; } ask_call;

static void ask_dial(const char *name, const char *number)
{
    if (!phone_connected()) { ui_toast("Kein Telefon verbunden"); return; }
    if (!number || !number[0]) return;
    ask_call.open = 1;
    snprintf(ask_call.name, sizeof ask_call.name, "%s", name && name[0] ? name : number);
    snprintf(ask_call.number, sizeof ask_call.number, "%s", number);
    ask_call.at = map_now_ms();
    plat_log("call: asked first");
}

static void draw_ask_call(void)
{
    float w = 360, h = 186, x = (GFX_W - w) / 2, y = (GFX_H - h) / 2;
    dim_screen();
    gfx_round_rect(x, y, w, h, 20, 0x1C1F24);
    text_center(FONT_BOLD, 18, x + w / 2, y + 18, C_TEXT, "Anrufen?");
    text_center_fit(FONT_BOLD, 20, x + w / 2, y + 50, w - 30, C_TEXT, ask_call.name);
    if (strcmp(ask_call.name, ask_call.number)) text_center_fit(FONT_REGULAR, 14, x + w / 2, y + 80, w - 30, C_TEXT_2, ask_call.number);
    pill_button(x + 16, y + h - 60, (w - 44) / 2, 46, ID_CALL_NO, C_TRACK, C_TEXT, 0, "Abbrechen");
    pill_button(x + 28 + (w - 44) / 2, y + h - 60, (w - 44) / 2, 46, ID_CALL_YES, C_OK, 0xFFFFFF, IC_PHONE, "Anrufen");
}

/* parking sensors: three bars per sensor, the near ones light up. The steps (30, 60, 120) are ours, the car beeps itself */
static void park_side(const int *v, float cx, float y, int dir)
{
    int k, b;
    for (k = 0; k < 4; k++)
        for (b = 0; b < 3; b++) {
            static const int limit[3] = { 30, 60, 120 };
            static const color_t lit[3] = { 0xFF453A, 0xFF9F0A, 0xFFD60A };
            float bw = 30 + 7 * b, gap = bw + 5;
            color_t c = v[k] <= 120 && v[k] <= limit[b] ? lit[v[k] <= 30 ? 0 : v[k] <= 60 ? 1 : 2] : 0x2C2F35;
            gfx_round_rect(cx + (k - 1.5f) * gap - bw / 2, y + dir * 13 * b + (k == 0 || k == 3 ? -dir * 5 : 0), bw, 8, 4, c);
        }
}

static void draw_park(void)
{
    float cx = GFX_W / 2, bw = 92, bh = ui.pop.park_front ? 120 : 150, top = ui.pop.park_front ? 76 : 40;
    int k, near_ = 255;
    dim_screen();
    gfx_round_rect(24, 12, GFX_W - 48, GFX_H - 24, 22, 0x15171B);
    gfx_round_rect(cx - bw / 2, top, bw, bh, 26, 0x3A3E45);
    gfx_round_rect(cx - bw / 2 + 10, top + 32, bw - 20, 24, 8, 0x1A1C20);
    gfx_round_rect(cx - bw / 2 + 12, top + bh - 32, bw - 24, 16, 6, 0x1A1C20);
    if (ui.pop.park_front) park_side(ui.pop.front, cx, top - 18, -1);
    park_side(ui.pop.rear, cx, top + bh + 10, 1);
    for (k = 0; k < 4; k++) {
        if (ui.pop.rear[k] < near_) near_ = ui.pop.rear[k];
        if (ui.pop.front[k] < near_) near_ = ui.pop.front[k];
    }
    gfx_text(FONT_BOLD, 18, 44, 30, C_TEXT, "Einparken");
    gfx_text(FONT_MEDIUM, 14, 44, 56, near_ <= 30 ? C_RED : C_TEXT_2, near_ <= 30 ? "Stopp" : near_ <= 120 ? "Abstand beachten" : "Frei");
    pill_button(GFX_W - 44 - 96, 28, 96, 40, ID_PARK_CLOSE, C_TRACK, C_TEXT, 0, "Schlie\xC3\x9F" "en");
}

/* power key in the car: dark screen with the clock */
static void draw_clock(void)
{
    char t[16];
    gfx_clear(0x000000);
    snprintf(t, sizeof t, "%d:%02d", ui.hour, ui.minute);
    text_center(FONT_BOLD, 72, GFX_W / 2, 78, 0xB8BCC4, t);
    if (ui.temp_text[0]) text_center(FONT_MEDIUM, 18, GFX_W / 2, 172, 0x70757E, ui.temp_text);
    region(0, 0, GFX_W, GFX_H, ID_CLOCK_OFF);
}

static void draw_fuel_note(void)
{
    float w = 340, h = 160, x = (GFX_W - w) / 2, y = (GFX_H - h) / 2;
    char t[64];
    dim_screen();
    gfx_round_rect(x, y, w, h, 20, 0x1C1F24);
    text_center(FONT_BOLD, 18, x + w / 2, y + 20, C_WARN, "Tank fast leer");
    if (ui.car.now_valid && ui.car.range_km > 0 && ui.car.range_km < 2000) snprintf(t, sizeof t, "Noch etwa %d km", ui.car.range_km);
    else strcpy(t, "Bitte bald tanken");
    text_center(FONT_REGULAR, 14, x + w / 2, y + 52, C_TEXT_2, t);
    pill_button(x + 16, y + h - 58, (w - 44) / 2, 42, ID_FUEL_LATER, C_TRACK, C_TEXT, 0, "Sp\xC3\xA4ter");
    pill_button(x + 28 + (w - 44) / 2, y + h - 58, (w - 44) / 2, 42, ID_FUEL_FIND, C_ACCENT, C_ON_ACCENT, 0, "Tankstellen");
}

/* traffic announcement of the car radio: a bar at the top, the screen below stays usable */
static void draw_ta(void)
{
    float w = 380, h = 48, x = CX + (CW - w) / 2, y = 8;
    gfx_round_rect(x, y, w, h, 16, 0x2C3036);
    gfx_text(FONT_BOLD, 14, x + 16, y + 6, C_TEXT, "Verkehrsdurchsage");
    gfx_text_fit(FONT_REGULAR, 12, x + 16, y + 26, w - 140, C_TEXT_2, ui.pop.ta_text[0] ? ui.pop.ta_text : "Autoradio");
    pill_button(x + w - 110, y + 6, 102, 36, ID_TA_STOP, C_TRACK, C_TEXT, 0, "Abbrechen");
}

/* user-shell.md §7.2: picture of the car with the open doors, while one is open */
static void draw_doors(void)
{
    static const char *names[6] = { "Fahrert\xC3\xBCr", "Beifahrert\xC3\xBCr", "Hinten links", "Hinten rechts", "Motorhaube", "Kofferraum" };
    float cx = 150, top = 46, bw = 84, bh = 190;
    int d = ui.car.doors, k, n = 0;
    float ty = 80;
    dim_screen();
    gfx_round_rect(24, 24, GFX_W - 48, GFX_H - 48, 22, 0x15171B);
    /* body */
    gfx_round_rect(cx - bw / 2, top, bw, bh, 30, 0x2C2F35);
    gfx_round_rect(cx - bw / 2 + 10, top + 46, bw - 20, 40, 10, 0x1A1C20);          /* windscreen */
    gfx_round_rect(cx - bw / 2 + 12, top + bh - 52, bw - 24, 26, 8, 0x1A1C20);      /* rear window */
    /* doors: bars on the sides, red when open */
    gfx_round_rect(cx - bw / 2 - 7, top + 70, 6, 46, 3, d & 1 ? C_RED : 0x3A3E45);
    gfx_round_rect(cx + bw / 2 + 1, top + 70, 6, 46, 3, d & 2 ? C_RED : 0x3A3E45);
    gfx_round_rect(cx - bw / 2 - 7, top + 120, 6, 40, 3, d & 4 ? C_RED : 0x3A3E45);
    gfx_round_rect(cx + bw / 2 + 1, top + 120, 6, 40, 3, d & 8 ? C_RED : 0x3A3E45);
    gfx_round_rect(cx - bw / 2 + 14, top - 6, bw - 28, 6, 3, d & 16 ? C_RED : 0x3A3E45);
    gfx_round_rect(cx - bw / 2 + 14, top + bh, bw - 28, 6, 3, d & 32 ? C_RED : 0x3A3E45);
    gfx_text(FONT_BOLD, 20, 250, 50, C_TEXT, "Offen");
    for (k = 0; k < 6; k++)
        if (d & (1 << k)) {
            gfx_circle(258, ty + 8, 4, C_RED);
            gfx_text(FONT_MEDIUM, 15, 270, ty, C_TEXT_2, names[k]);
            ty += 26;
            n++;
        }
    (void)n;
}

/* ---------------------------------------------------------------- settings */

/* settings: an overview of groups (tiles), each group a list of rows */
enum { SET_VOICE, SET_CAMS, SET_SPEEDWARN, SET_NAVI, SET_ETA_RESET, SET_AVOID_MW, SET_ECO_ROUTE, SET_NIGHT,
       SET_ECO, SET_BREAK, SET_ICE, SET_TRIPS_CLEAR,
       SET_RECONNECT, SET_NAMES, SET_MIC, SET_MIC_NS,
       SET_RESUME, SET_RESCAN,
       SET_THEME, SET_DIAG, SET_SEAT, SET_ABOUT, SET_COUNT };
enum { G_NAVI, G_DRIVE, G_PHONE, G_ESP, G_SYSTEM, G_COUNT };
static const struct { const char *title; int icon; color_t color; signed char rows[10]; } set_groups[G_COUNT] = {
    { "Navigation",       IC_NAVI,  A_NAVI,    { SET_VOICE, SET_CAMS, SET_SPEEDWARN, SET_AVOID_MW, SET_ECO_ROUTE, SET_NIGHT, SET_NAVI, SET_ETA_RESET, -1 } },
    { "Fahren & Auto",    IC_CAR,   A_CAR,     { SET_ECO, SET_BREAK, SET_ICE, SET_TRIPS_CLEAR, -1 } },
    { "Telefon",          IC_PHONE, A_PHONE,   { SET_RECONNECT, SET_NAMES, SET_MIC, SET_MIC_NS, -1 } },
    { "ESP32",            IC_LIVE,  A_DEVICES, { -1 } },
    { "System",           IC_SETUP, A_SETUP,   { SET_THEME, SET_DIAG, SET_SEAT, SET_ABOUT, -1 } },
};
static int setup_group = -1;                   /* -1 = the overview */
static unsigned trips_clear_until;             /* "Fahrtenbuch leeren": armed by the first tap until then */

static int group_rows(int g)
{
    int n = 0;
    while (n < 10 && set_groups[g].rows[n] >= 0) n++;
    return n;
}

/* one line for the settings row: where the ESP32 stands, in the order the driver sets it up */
static int esp_paired(void)
{
    int k;
    for (k = 0; k < bt.paired_count; k++) if (bt.paired[k].module) return 1;
    return 0;
}

static int esp_online(void) { return settings.esp_port[0] && esp_connected(ui.now_ms) && esp.wlan && esp.internet; }

static const char *esp_status_text(void)
{
    if (strcmp(settings.esp_port, "bt"))
        return settings.esp_port[0] ? "Per Kabel eingerichtet (settings.txt)" : "Aus \xC2\xB7 Wetter, Spritpreise, Suche, Cover";
    if (!espbt.connected && !esp_paired()) return "Nicht gekoppelt: ESP32 einschalten, unter Bluetooth \xE2\x80\x9E" "Suchen\xE2\x80\x9C";
    if (!espbt.connected) return "Gekoppelt \xC2\xB7 verbindet \xE2\x80\xA6";
    if (!esp_connected(ui.now_ms)) return "Mit dem ESP32 verbunden \xC2\xB7 wartet auf Daten \xE2\x80\xA6";
    if (!esp.wlan) return "Verbunden \xC2\xB7 kein WLAN (iPhone-Hotspot an?)";
    if (!esp.internet) return "Verbunden \xC2\xB7 WLAN ohne Internet";
    return "Online \xC2\xB7 Internet \xC3\xBC" "ber das iPhone";
}

static const char *esp_short_status(void)
{
    if (strcmp(settings.esp_port, "bt")) return settings.esp_port[0] ? "per Kabel" : "aus";
    if (!esp_paired()) return "nicht gekoppelt";
    if (!esp_connected(ui.now_ms)) return "verbindet \xE2\x80\xA6";
    if (!esp.wlan) return "kein WLAN";
    return esp.internet ? "online" : "ohne Internet";
}

/* one line under a group tile: what is set there now */
static void group_summary(int g, char *b)
{
    switch (g) {
    case G_NAVI: sprintf(b, "Ansagen %s%s", settings.voice_on ? "an" : "aus",
                         settings.avoid_motorway ? " \xC2\xB7 ohne AB" : settings.eco_route ? " \xC2\xB7 Spar" : ""); break;
    case G_DRIVE: {
        int on = !settings.eco_off + !settings.break_off + !settings.ice_off;
        sprintf(b, "%d Hinweise an", on); break;
    }
    case G_PHONE: strcpy(b, phone_connected() ? "verbunden" : "nicht verbunden"); break;
    case G_ESP: strcpy(b, esp_short_status()); break;
    default: sprintf(b, "Version %s", ui.version); break;
    }
}

static void draw_setup_groups(void)
{
    float top = header("Einstellungen", 0), gap = 8, w = (CW - 2 * gap) / 3, h = (GFX_H - top - 8 - gap) / 2;
    int g;
    for (g = 0; g < G_COUNT; g++) {
        float x = CX + (g % 3) * (w + gap), y = top + (g / 3) * (h + gap);
        int id = ID_ROW + g;
        char b[64];
        gfx_round_rect(x, y, w, h, 16, pressed == id ? C_CARD_HI : C_CARD);
        gfx_round_rect(x + 12, y + 12, 36, 36, 10, set_groups[g].color);
        icon_c(set_groups[g].icon, x + 20, y + 20, 20, 2.2f, 0xFFFFFF);
        gfx_text_fit(FONT_SEMIBOLD, 14, x + 12, y + h - 44, w - 20, C_TEXT, set_groups[g].title);
        group_summary(g, b);
        gfx_text_fit(FONT_REGULAR, 12, x + 12, y + h - 23, w - 20,
                     g == G_ESP && !strcmp(b, "online") ? C_OK : C_MUTED, b);
        region(x, y, w, h, id);
    }
}

static void draw_setup(void)
{
    float top, lx = CX, lw = CW, ly, lh, rh = 58;
    int first, k, n;
    if (setup_group < 0) { draw_setup_groups(); return; }
    top = header(set_groups[setup_group].title, 1);
    ly = top; lh = GFX_H - top;
    n = group_rows(setup_group);
    first = list_begin(&list_setup, lx, ly, lw, lh, n, rh);
    for (k = first; k < n && k * rh - list_setup.scroll < lh; k++) {
        float y = ly + k * rh - list_setup.scroll;
        const char *title = "", *sub = "";
        int sw = -1, id = ID_ROW + k, chevron = 0, item = set_groups[setup_group].rows[k];
        char b[96];
        switch (item) {
        case SET_VOICE: title = "Sprachansagen";
            sub = voice_available() ? "Abbiegehinweise und Warnungen ansagen" : "Keine Ansagen installiert (Ordner voice)";
            sw = settings.voice_on; break;
        case SET_CAMS: title = "Blitzerwarnung";
            if (cam_count()) { sprintf(b, "%d feste Blitzer \xC2\xB7 Fahrer: Nutzung verboten (\xC2\xA7 23 StVO)", cam_count()); sub = b; }
            else sub = "Keine Blitzerdaten (blitzer.bin)";
            sw = settings.cam_warn; break;
        case SET_ECO: title = "Spritspar-Tipps";
            sub = "Tipps beim Fahren \xC2\xB7 Bewertung unter Auto, Sparen"; sw = !settings.eco_off; break;
        case SET_SPEEDWARN: title = "Tempo-Warnung";
            sub = "Tempo rot, wenn deutlich \xC3\xBC" "ber dem Limit"; sw = !settings.speed_warn_off; break;
        case SET_ETA_RESET: title = "Gelernte Fahrzeiten zur\xC3\xBC" "cksetzen";
            sprintf(b, "Ankunftszeit lernt aus deinen Fahrten \xC2\xB7 jetzt %d / %d / %d %%",
                    settings.eta[0] / 10, settings.eta[1] / 10, settings.eta[2] / 10); sub = b; chevron = 1; break;
        case SET_THEME: title = "Darstellung";
            sub = settings.theme == 1 ? "Immer hell" : settings.theme == 2 ? "Immer dunkel"
                  : "Automatisch: hell am Tag, dunkel nach Sonnenuntergang";
            chevron = 1; break;
        case SET_AVOID_MW: title = "Autobahn meiden"; sub = "Neue Routen ohne Autobahn, wenn es geht"; sw = settings.avoid_motorway; break;
        case SET_ECO_ROUTE: title = "Spar-Route";
            sub = "Etwas k\xC3\xBCrzer und langsamer: weniger Sprit"; sw = settings.eco_route; break;
        case SET_NIGHT: title = "Nachtmodus"; sub = "Karte noch dunkler nach Sonnenuntergang (dunkle Darstellung)"; sw = !settings.night_off; break;
        case SET_BREAK: title = "Pausen-Hinweis"; sub = "Nach 2 Stunden Fahrt, dann alle 30 Minuten"; sw = !settings.break_off; break;
        case SET_ICE: title = "Gl\xC3\xA4ttewarnung"; sub = "Bei 3 \xC2\xB0" "C oder k\xC3\xA4lter, einmal pro Fahrt"; sw = !settings.ice_off; break;
        case SET_TRIPS_CLEAR: title = "Fahrtenbuch leeren";
            if (ui.now_ms < trips_clear_until) sub = "Nochmal tippen: alle Fahrten l\xC3\xB6schen";
            else { sprintf(b, "%d Fahrten gespeichert", dr_trip_count); sub = b; }
            chevron = 1; break;
        case SET_RECONNECT: title = "Telefon automatisch verbinden"; sub = "Versucht es l\xC3\xA4nger als das Original (bis 10 Min.)"; sw = settings.auto_reconnect; break;
        case SET_MIC: {
            static const char *const v[4] = { "Wie original", "Leiser", "Lauter", "Viel lauter" };
            title = "Mikrofon beim Telefonieren";
            sprintf(b, "%s \xC2\xB7 tippen zum \xC3\x84ndern, im Gespr\xC3\xA4" "ch sofort", v[settings.mic_level & 3]); sub = b; break;
        }
        case SET_MIC_NS: {
            static const char *const v[4] = { "Wie original (leicht)", "Stark", "Sehr stark", "Aus" };
            title = "Ger\xC3\xA4uschfilter (Fahrger\xC3\xA4usche)";
            sprintf(b, "%s \xC2\xB7 tippen zum \xC3\x84ndern", v[settings.mic_ns & 3]); sub = b; break;
        }
        case SET_NAMES: title = "Namen tauschen"; sub = bt_name_swap ? "Anzeige: Nachname Vorname" : "Anzeige: Vorname Nachname"; sw = settings.name_swap; break;
        case SET_RESUME: title = "Musik fortsetzen"; sub = "Letzten Titel beim Start bereitstellen"; sw = settings.resume_music; break;
        case SET_NAVI: title = "OpenStreetMap-Navi (Navit)";
            sub = platform_command(CMD_HAVE_NAVIT) ? (settings.use_navit ? "Navi-Taste \xC3\xB6" "ffnet Navit" : "Navi-Taste \xC3\xB6" "ffnet das alte Navi")
                                                   : "Nicht installiert: Navi-Taste \xC3\xB6" "ffnet das alte Navi";
            sw = settings.use_navit; break;
        case SET_RESCAN: title = "Musikbibliothek neu einlesen";
            if (pl.scanning) { sprintf(b, "L\xC3\xA4uft: %d Dateien", pl.scanned_files); sub = b; }
            else { sprintf(b, "%d Titel \xC2\xB7 %d Alben", pl.track_count, pl.album_count); sub = b; }
            chevron = 1; break;
        case SET_DIAG: title = "Diagnose aufzeichnen"; sub = "Systemmeldungen in diag.log (max. 512 KB)"; sw = ui.diagnostics; break;
        case SET_SEAT:
            if (shell.active) { title = "Jetzt in Standby"; sub = "Bildschirm aus, Musik pausiert"; chevron = 1; break; }
            title = "Zur SEAT-Oberfl\xC3\xA4" "che"; sub = "Zur\xC3\xBC" "ck: more, dann Neue Oberfl\xC3\xA4" "che"; chevron = 1; break;
        case SET_ABOUT: title = "Neue Oberfl\xC3\xA4" "che"; sprintf(b, "Version %s", ui.version); sub = b; break;
        }
        if (pressed == id && item != SET_ABOUT) gfx_round_rect(lx, y + 2, lw, rh - 4, 10, C_CARD_HI);
        gfx_text_fit(FONT_SEMIBOLD, 15, lx + 8, y + 10, lw - 90, item == SET_TRIPS_CLEAR && ui.now_ms < trips_clear_until ? C_RED : C_TEXT, title);
        gfx_text_fit(FONT_REGULAR, 12, lx + 8, y + 31, lw - 90, C_MUTED, sub);
        if (sw >= 0) toggle(lx + lw - 58, y + (rh - 28) / 2, sw);
        if (chevron) icon_c(IC_CHEVRON_R, lx + lw - 30, y + rh / 2 - 8, 16, 2.0f, 0x4A4E56);
        if (k + 1 < n) separator(lx + 8, y + rh - 1, lw - 8);
        if (item != SET_ABOUT) row_region(lx, y, lw, rh, ly, lh, id);
    }
    list_end(&list_setup, lx, ly, lw, lh);
}

/* ---------------------------------------------------------------- ESP32 setup page */

static void open_screen(int s);
/* one step of the checklist: done = green tick, busy = amber ring, else grey ring */
static void esp_step(float x, float y, float w, int done, int busy, const char *title, const char *detail)
{
    if (done) {
        gfx_circle(x + 11, y + 11, 11, C_OK);
        icon_c(IC_CHECK, x + 3, y + 3, 16, 2.6f, 0xFFFFFF);
    } else {
        gfx_circle(x + 11, y + 11, 11, busy ? C_WARN : 0x3A3D43);
        gfx_circle(x + 11, y + 11, 8.5f, C_GROUND);
    }
    gfx_text_fit(FONT_SEMIBOLD, 14, x + 32, y + 3, w - 32, done ? C_TEXT : busy ? C_TEXT : C_MUTED, title);
    if (detail && detail[0])
        text_right(FONT_REGULAR, 12, x + w, y + 5, done ? C_TEXT_2 : C_MUTED, detail);
}

/* the chain Garmin - ESP32 - hotspot - internet, one step after the other: green where it works, the step that is being
 * worked on in the accent colour. What is behind the ESP32 is only known once its data comes */
static void esp_chain(float x, float y, float w, int on, int bt_up, int data, int wlan, int net)
{
    static const char *const names[4] = { "Garmin", "ESP32", "iPhone-Hotspot", "Internet" };
    static const char *const links[3] = { "Bluetooth", "WLAN", "" };
    int ok[4], k, now_at;
    float step = (w - 60) / 3;
    ok[0] = 1; ok[1] = bt_up; ok[2] = bt_up && data && wlan; ok[3] = ok[2] && net;
    for (now_at = 1; now_at < 4 && ok[now_at]; now_at++) { }
    if (!on) now_at = 9;
    for (k = 0; k < 3; k++) {
        float x0 = x + 30 + k * step, x1 = x0 + step;
        gfx_round_rect(x0 + 12, y + 11, step - 24, 4, 2, ok[k + 1] ? C_OK : k + 1 == now_at ? C_ACCENT : 0x3A3D43);
        if (links[k][0]) text_center(FONT_REGULAR, 10, (x0 + x1) / 2, y - 4, ok[k + 1] ? C_TEXT_2 : C_MUTED, links[k]);
    }
    for (k = 0; k < 4; k++) {
        float cx = x + 30 + k * step;
        gfx_circle(cx, y + 13, 10, ok[k] ? C_OK : k == now_at ? C_ACCENT : 0x3A3D43);
        if (ok[k]) icon_c(IC_CHECK, cx - 7, y + 6, 14, 2.6f, 0xFFFFFF);
        else gfx_circle(cx, y + 13, 7, C_CARD);
        text_center(FONT_MEDIUM, 11, cx, y + 28, ok[k] || k == now_at ? C_TEXT : C_MUTED, names[k]);
    }
}

/* from pan-1.6 on the ESP32 answers to "navi.local" in the hotspot */
static int esp_names_itself(void)
{
    int major = 0, minor = 0;
    return sscanf(esp.version, "pan-%d.%d", &major, &minor) == 2 && (major > 1 || (major == 1 && minor >= 6));
}

static void esp_info(float x, float y, float w, const char *label, const char *value, color_t c)
{
    gfx_text_fit(FONT_REGULAR, 11, x, y, w, C_MUTED, label);
    gfx_text_fit(FONT_SEMIBOLD, 14, x, y + 15, w, c, value);
}

static void draw_esp(void)
{
    float top = header("ESP32", 1), w3 = (CW - 24) / 3, y;
    int on = !strcmp(settings.esp_port, "bt"), cable = settings.esp_port[0] && !on;
    int up = settings.esp_port[0] && esp_connected(ui.now_ms);
    int can_reset = up && esp.up_s >= 0;
    int linked = up || (on && espbt.connected);          /* Bluetooth stands, data may still be missing */
    char v[48];

    /* on / off, top right */
    if (!cable) {
        text_right(FONT_MEDIUM, 13, CX + CW - 66, CY + 9, C_TEXT_2, "Benutzen");
        toggle(CX + CW - 58, CY + 2, on);
        region(CX + CW - 150, CY - 4, 150, 40, ID_ESP_ONOFF);
    }
    /* how far the connection reaches */
    gfx_round_rect(CX, top, CW, 62, 16, C_CARD);
    esp_chain(CX + 4, top + 16, CW - 8, settings.esp_port[0] != 0, linked, up, esp.wlan, esp.internet);
    y = top + 70;
    gfx_circle(CX + 8, y + 8, 5, !settings.esp_port[0] ? C_MUTED : up && esp.internet ? C_OK : linked ? C_WARN : C_RED);
    gfx_text_fit(FONT_SEMIBOLD, 13, CX + 20, y, CW - 20, C_TEXT,
                 !up ? esp_status_text() : esp.internet ? "Online \xC2\xB7 Internet \xC3\xBC" "ber das iPhone"
                 : esp.wlan ? "Verbunden \xC2\xB7 WLAN ohne Internet" : "Verbunden \xC2\xB7 kein WLAN (iPhone-Hotspot an?)");

    /* details */
    y += 24;
    esp_info(CX, y, w3, "Firmware", esp.seen && esp.version[0] ? esp.version : "\xE2\x80\x93", C_TEXT);
    if (up && esp.wlan && esp.rssi < 0) {
        sprintf(v, "%d dBm \xC2\xB7 %s", esp.rssi, esp.rssi >= -60 ? "gut" : esp.rssi >= -72 ? "mittel" : "schwach");
        {   /* with navi.local the number moves up here: still needed if the iPhone does not find the name */
            char l[40];
            if (esp_names_itself() && esp.ip[0]) sprintf(l, "WLAN %.20s", esp.ip); else strcpy(l, "WLAN-Signal");
            esp_info(CX + w3 + 12, y, w3, l, v, esp.rssi >= -72 ? C_TEXT : C_WARN);
        }
    } else esp_info(CX + w3 + 12, y, w3, "WLAN-Signal", "\xE2\x80\x93", C_MUTED);
    if (esp.last_rx_ms && settings.esp_port[0]) {
        unsigned s = (ui.now_ms - esp.last_rx_ms) / 1000;
        if (s < 60) sprintf(v, "vor %u s", s); else if (s < 3600) sprintf(v, "vor %u min", s / 60); else strcpy(v, "vor \xC3\xBC" "ber 1 h");
        esp_info(CX + 2 * (w3 + 12), y, w3, "Letzte Daten", v, up ? C_TEXT : C_WARN);
    } else esp_info(CX + 2 * (w3 + 12), y, w3, "Letzte Daten", "noch keine", C_MUTED);
    y += 37;
    if (up && esp.up_s >= 0) {
        long m = esp.up_s / 60;
        if (m < 60) sprintf(v, "%ld min", m); else sprintf(v, "%ld h %02ld min", m / 60, m % 60);
        esp_info(CX, y, w3, "ESP32 l\xC3\xA4uft seit", v, C_TEXT);
    } else esp_info(CX, y, w3, "ESP32 l\xC3\xA4uft seit", "\xE2\x80\x93", C_MUTED);
    if (esp.reset_why[0]) {                       /* why it started last: "Spannung" = brownout, too little current */
        const char *r = esp.reset_why;
        int bad = !strcmp(r, "Spannung") || !strcmp(r, "Absturz") || !strcmp(r, "Watchdog");
        if (!strcmp(r, "Spannung")) r = "Strom schwach";
        else if (!strcmp(r, "Strom-an")) r = "normal";
        else if (!strcmp(r, "Neustart")) r = "auf Wunsch";
        esp_info(CX + w3 + 12, y, w3, "Letzter Start", r, bad ? C_WARN : C_TEXT);
    } else {
        sprintf(v, "%d", esp.links);
        esp_info(CX + w3 + 12, y, w3, "Verbindungen", v, C_TEXT);
    }
    if (esp.error[0]) esp_info(CX + 2 * (w3 + 12), y, w3, "Letzter Fehler", esp.error, C_WARN);
    else if (up && esp.ip[0]) esp_info(CX + 2 * (w3 + 12), y, w3, "iPhone-Seite", esp_names_itself() ? "navi.local" : esp.ip, C_ACCENT);   /* Safari: http://<that> */
    else esp_info(CX + 2 * (w3 + 12), y, w3, "Letzter Fehler", "keiner", C_TEXT);

    /* actions */
    y = GFX_H - 46;
    pill_button(CX, y, (CW - 10) / 2, 38, ID_ESP_RECONNECT, settings.esp_port[0] ? C_ACCENT : C_CARD,
                settings.esp_port[0] ? C_ON_ACCENT : C_MUTED, IC_REFRESH, "Neu verbinden");
    pill_button(CX + (CW + 10) / 2, y, (CW - 10) / 2, 38, ID_ESP_RESET, C_CARD, can_reset ? C_TEXT : C_MUTED,
                IC_SETUP, "ESP32 neu starten");
}

static void esp_action(int id)
{
    switch (id) {
    case ID_ESP_ONOFF:
        if (settings.esp_port[0] && strcmp(settings.esp_port, "bt")) break;     /* cable: set in settings.txt */
        strcpy(settings.esp_port, strcmp(settings.esp_port, "bt") ? "bt" : "");
        platform_command(CMD_SAVE_SETTINGS);
        platform_command(CMD_ESP_MODE);
        plat_log("esp: %s", settings.esp_port[0] ? "on" : "off");
        ui_toast(settings.esp_port[0] ? "Datenmodul an \xC2\xB7 verbindet sich" : "Datenmodul aus");
        break;
    case ID_ESP_RECONNECT:
        if (!settings.esp_port[0]) { ui_toast("Erst oben einschalten"); break; }
        plat_log("esp: reconnect asked for");
        ui_toast(platform_command(CMD_ESP_RECONNECT) ? "Verbindung wird neu aufgebaut \xE2\x80\xA6" : "Nicht m\xC3\xB6glich");
        break;
    case ID_ESP_RESET:
        if (!settings.esp_port[0] || !esp_connected(ui.now_ms)) { ui_toast("ESP32 ist nicht verbunden"); break; }
        if (esp.up_s < 0) { ui_toast("Diese ESP32-Firmware kann das noch nicht"); break; }
        esp_restart_module();
        plat_log("esp: restart asked for");
        ui_toast("ESP32 startet neu \xC2\xB7 ca. 20 Sekunden");
        break;
    }
}

/* ---------------------------------------------------------------- radio */

static void radio_car(float top)
{
    static const char *const names[3] = { "UKW", "MW", "DAB" };
    const float lw = 192, lx = CX + lw + 12, rw = CW - lw - 12;
    const carradio_t *c = &car_radio;
    float x = CX, y;
    int k, first, shown = 0;

    if (!c->linked) {
        text_center(FONT_BOLD, 18, CX + CW / 2, top + 70, C_TEXT, "Das Autoradio antwortet nicht");
        text_center(FONT_REGULAR, 13, CX + CW / 2, top + 98, C_MUTED, "Im Auto: Radio einschalten");
        return;
    }
    for (k = 0; k < 3; k++) shown += k < 2 ? !c->has_list || c->has[k + 1] : c->has[3];
    if (!shown) shown = 1;
    for (k = 0; k < 3; k++) {                        /* only what this radio has; FM and AM if it did not say */
        float w = (lw - 6 * (shown - 1)) / shown;
        if (!(k < 2 ? !c->has_list || c->has[k + 1] : c->has[3])) continue;
        pill_button(x, top, w, 36, ID_RADIO_FM + k, c->source == k + 1 ? A_RADIO : C_CARD, c->source == k + 1 ? 0x1A1200 : C_TEXT, 0, names[k]);
        x += w + 6;
    }
    y = top + 50;
    if (carradio_tuner()) {
        const char *name = c->line[0][0] ? c->line[0] : c->text[0] ? c->text : c->place[0] ? c->place : "Radio";
        const char *song = c->line[1][0] ? c->line[1] : name != c->text ? c->text : "";
        gfx_text_fit(FONT_BOLD, 21, CX, y, lw, C_TEXT, name);
        if (name != c->place) gfx_text_fit(FONT_MEDIUM, 14, CX, y + 28, lw, A_RADIO, c->place);
        gfx_text_fit(FONT_MEDIUM, 14, CX, y + 54, lw, C_TEXT_2, song);
        gfx_text_fit(FONT_REGULAR, 13, CX, y + 74, lw, C_MUTED, c->line[2]);
        y = GFX_H - 12 - 24;
        if (c->source != CR_DAB) {
            round_button(CX + 20, y, 20, ID_RADIO_DOWN, C_CARD, C_TEXT_2, IC_CHEVRON_L, 18);
            round_button(CX + lw - 20, y, 20, ID_RADIO_UP, C_CARD, C_TEXT_2, IC_CHEVRON_R, 18);
        }
        round_button(CX + lw / 2 - 25, y, 22, ID_RADIO_PREV, C_CARD, C_TEXT, IC_PREV, 20);
        round_button(CX + lw / 2 + 25, y, 22, ID_RADIO_NEXT, C_CARD, C_TEXT, IC_NEXT, 20);
    } else {
        gfx_text_fit(FONT_BOLD, 18, CX, y, lw, C_TEXT, c->source == CR_UNIT ? "Garmin ist zu h\xC3\xB6ren" : c->source == CR_CD ? "CD l\xC3\xA4uft" : "Anderes l\xC3\xA4uft");
        gfx_text_fit(FONT_REGULAR, 13, CX, y + 28, lw, C_MUTED, "Oben Radio ausw\xC3\xA4hlen");
    }

    if (!c->count) {
        if (carradio_tuner()) text_center(FONT_REGULAR, 13, lx + rw / 2, top + 80, C_MUTED, "Senderliste kommt\xE2\x80\xA6");
        return;
    }
    first = list_begin(&list_radio, lx, top, rw, GFX_H - top, c->count, 46);
    for (k = first; k < c->count && k * 46 - list_radio.scroll < GFX_H - top; k++) {
        float ry = top + k * 46 - list_radio.scroll;
        int id = ID_ROW + k, now = c->line[0][0] && !strcmp(c->station[k].name, c->line[0]);
        char b[8];
        gfx_round_rect(lx, ry + 2, rw - 8, 42, 12, pressed == id ? C_CARD_HI : C_CARD);
        sprintf(b, "%d", c->station[k].pos);
        text_center(FONT_MEDIUM, 13, lx + 18, ry + 23 - gfx_line_height(13) / 2, now ? A_RADIO : C_MUTED, b);
        gfx_text_fit(FONT_MEDIUM, 15, lx + 36, ry + 23 - gfx_line_height(15) / 2, rw - 52, now ? A_RADIO : C_TEXT, c->station[k].name);
        row_region(lx, ry, rw, 46, top, GFX_H - top, id);
    }
    list_end(&list_radio, lx, top, rw, GFX_H - top);
}

static void radio_web(float top)
{
    const float w = (CW - 16) / 3;
    float y = top + 84;
    int k;
    for (k = 0; k < WR_CHANNELS; k++) {
        float x = CX + k * (w + 8);
        int on = k == wr.channel, live = on && wr.wanted;
        color_t bg = live ? A_RADIO : pressed == ID_WEB0 + k ? C_CARD_HI : C_CARD;
        gfx_round_rect(x, top, w, 66, 14, bg);
        text_center(FONT_BOLD, 20, x + w / 2, top + 11, live ? 0x1A1200 : on ? A_RADIO : C_TEXT, wr_channels[k].name);
        text_center(FONT_MEDIUM, 11, x + w / 2, top + 40, live ? 0x1A1200 : C_MUTED, wr_channels[k].line);
        region(x, top, w, 66, ID_WEB0 + k);
    }
    if (wr.wanted && wr.title[0]) {
        gfx_text_fit(FONT_BOLD, 19, CX, y, CW, C_TEXT, wr.title);
        gfx_text_fit(FONT_MEDIUM, 14, CX, y + 26, CW, C_TEXT_2, wr.artist);
    } else {
        gfx_text_fit(FONT_BOLD, 19, CX, y, CW, C_TEXT, "DJ Enrico Ostendorf");
        gfx_text_fit(FONT_MEDIUM, 14, CX, y + 26, CW, C_TEXT_2, wr.wanted ? wr_channels[wr.channel].line : "Sender antippen, l\xC3\xA4uft \xC3\xBC" "ber das Internet vom Handy");
    }
    round_button(CX + 30, GFX_H - 12 - 30, 30, ID_WEB_PLAY, wr.wanted ? C_TEXT : A_RADIO, wr.wanted ? C_GROUND : 0x1A1200, wr.wanted ? IC_PAUSE : IC_PLAY, 26);
    gfx_text_fit(FONT_SEMIBOLD, 14, CX + 74, GFX_H - 58, CW - 74, wr.state == WR_FAILED ? C_WARN : wr.state == WR_PLAYING ? C_OK : C_TEXT_2, web_state());
    gfx_text_fit(FONT_REGULAR, 12, CX + 74, GFX_H - 38, CW - 74, C_MUTED,
                 wr.wanted && wr.error[0] ? (strstr(wr.error, "Internet") ? "ESP32 ohne Internet \xC2\xB7 Handy-Hotspot an?" : wr.error)
                 : wr.wanted && wr.rate >= 0 && wr.rate < 20 ? "Die Bluetooth-Verbindung zum ESP32 schafft das nicht"
                 : "Braucht rund 90 MB Handy-Daten pro Stunde");
}

static void draw_radio(void)
{
    static const char *const tabs[2] = { "Autoradio", "Enrico Ostendorf" };
    segments(CX, CY, CW, 2, tabs, settings.radio_tab, ID_RADIO_TAB0);
    if (settings.radio_tab) radio_web(CY + 44); else radio_car(CY + 44);
}

/* ---------------------------------------------------------------- public */

void ui_init(void)
{
    memset(&ui, 0, sizeof ui);
    ui.media_source = -1;
    strcpy(ui.version, "0.5");
    screen = SCREEN_DASH;
    toast[0] = 0;
    drive_load();
}

int ui_screen(void) { return screen; }

static int call_view(void) { return bt.available && phone_in_call() && !call_hidden; }

static unsigned draw_ms_content, draw_ms_dock, draw_ms_over;
void ui_draw_times(unsigned *content, unsigned *dock, unsigned *overlays)
{
    *content = draw_ms_content; *dock = draw_ms_dock; *overlays = draw_ms_over;
}

/* nothing lies over the page */
static int plain_screen(void)
{
    return !call_view() && !bt.pair_request && !ask_call.open &&
           !shell_overlay() && !ui.pop.ta && !siri_active() && !(toast[0] && ui.now_ms < toast_until + 200) && !pressed &&
           !(bt.available && phone_in_call());
}
/* the start page or the navigation with nothing lying over it */
static int plain_map_screen(void) { return (screen == SCREEN_DASH || screen == SCREEN_NAVI) && map_loaded() && plain_screen(); }

static int drawn_plain, drawn_media, drawn_screen, drawn_light;          /* what the last whole picture was */
static unsigned drawn_ms;

/* Between two fixes only the map moves: draws just that (and what lies on it) over the last whole picture and tells
 * the rectangle. Returns 0 when everything has to be drawn. The dock, the cards and the unchanged half of the screen
 * took more than half of the 61 ms of a picture (log 2026-12-19). */
int ui_draw_map(int *x, int *y, int *w, int *h)
{
    unsigned t0 = map_now_ms();
    if (!drawn_plain || drawn_screen != (int)screen || t0 - drawn_ms > 1500 || !plain_map_screen()) return 0;
    theme_pick();
    if (gfx_theme_light() != drawn_light) return 0;
    regions_off = 1; map_set_moving(1);
    if (screen == SCREEN_DASH) {
        *x = CX; *y = CY; *w = DASH_MAP_W; *h = CH;
        dash_map(CX, CY, DASH_MAP_W, CH);
    } else {
        *x = DOCK_W; *y = 0; *w = GFX_W - DOCK_W; *h = GFX_H;
        gfx_clip(*x, *y, *w, *h);
        draw_navi();
        gfx_noclip();
    }
    regions_off = 0; map_set_moving(0);
    draw_ms_content = map_now_ms() - t0; draw_ms_dock = draw_ms_over = 0;
    return 1;
}

/* The player's page: every second only the bar and the two times move. Draws just that over the last whole picture (3 ms
 * instead of 74, measured on the unit for the whole page) and tells the rectangle; 0 = everything has to be drawn. */
int ui_draw_progress(int *x, int *y, int *w, int *h)
{
    unsigned t0 = map_now_ms();
    np_t n;
    if (screen != SCREEN_MEDIA || drawn_screen != (int)screen || !drawn_media || t0 - drawn_ms > 20000 || !plain_screen()) return 0;
    n = now_playing();
    if (!n.available || !n.cover) return 0;
    *x = (int)DASH_X - 2; *y = MEDIA_BAR_Y - 2; *w = GFX_W - *x; *h = 30;
    theme_pick();
    regions_off = 1; gfx_keep(1);
    gfx_clip(*x, *y, *w, *h);
    gfx_image(0, 0, BD_W, GFX_H, media_backdrop(n.cover), 0);
    progress_bar(DASH_X, MEDIA_BAR_Y, DASH_W, n.pos_s, n.len_s, 0);
    gfx_noclip();
    gfx_keep(0); regions_off = 0;
    draw_ms_content = map_now_ms() - t0; draw_ms_dock = draw_ms_over = 0;
    return 1;
}

static void ui_draw_all(void);
void ui_draw(void)
{
    ui_draw_all();
    drawn_media = screen == SCREEN_MEDIA && plain_screen();
    drawn_plain = plain_map_screen(); drawn_screen = screen; drawn_light = gfx_theme_light(); drawn_ms = map_now_ms();
}
static void ui_draw_all(void)
{
    unsigned t0 = map_now_ms(), t1 = t0, t2 = t0;
    region_count = 0;
    list_area_count = 0;
    gfx_noclip();
    theme_pick();
    if (call_view() || (screen != SCREEN_MEDIA && screen != SCREEN_KARAOKE)) gfx_clear(C_GROUND);        /* those two fill all of it themselves */
    if (call_view()) {
        if (call_keys_open && !bt_ringing()) draw_call_keys();
        else draw_call();
    } else {
        switch (screen) {
        case SCREEN_DASH:    draw_dash(); break;
        case SCREEN_HOME:    draw_home(); break;
        case SCREEN_MEDIA:   draw_media(); break;
        case SCREEN_KARAOKE: draw_karaoke(); break;
        case SCREEN_LIBRARY: draw_library(); break;
        case SCREEN_ALBUM:   draw_album(); break;
        case SCREEN_PHONE:   draw_phone(); break;
        case SCREEN_CONTACT: draw_contact(); break;
        case SCREEN_CAR:     draw_car(); break;
        case SCREEN_DEVICES: draw_devices(); break;
        case SCREEN_PAIR:    draw_pair(); break;
        case SCREEN_SETUP:   draw_setup(); break;
        case SCREEN_ESP:     draw_esp(); break;
        case SCREEN_RADIO:   draw_radio(); break;
        case SCREEN_LIVE:    draw_live(); break;
        case SCREEN_NAVI:    draw_navi(); break;
        }
        t1 = map_now_ms();
        draw_dock();
        if (bt.available && phone_in_call() && call_hidden && !bt_ringing()) draw_call_pill();
    }
    t2 = map_now_ms();
    if (t1 == t0) t1 = t2;
    if (ask_call.open && (phone_in_call() || !phone_connected() || map_now_ms() - ask_call.at > 15000)) ask_call.open = 0;
    if (bt.pair_request) {
        region_count = 0;                /* modal: only the dialog's buttons */
        draw_pair_dialog();
    } else if (ask_call.open) {
        region_count = 0;
        list_area_count = 0;
        draw_ask_call();
    } else {
        int over = shell_overlay();
        if (over == OV_STANDBY || (over && !call_view())) {
            region_count = 0;
            list_area_count = 0;
            if (over == OV_STANDBY) draw_standby();
            else if (over == OV_PARK) draw_park();
            else if (over == OV_DOORS) draw_doors();     /* closes by itself when every door is shut */
            else if (over == OV_CLOCK) { draw_clock(); return; }
            else draw_fuel_note();
        } else if (ui.pop.ta && !call_view()) draw_ta();
    }
    draw_toast();
    if (siri_active() && shell_overlay() != OV_STANDBY && !bt.pair_request) draw_siri_glow();
    draw_ms_content = t1 - t0; draw_ms_dock = t2 - t1; draw_ms_over = map_now_ms() - t2;
}

int ui_tick(void)
{
    static int was_call, was_online = -1;
    int redraw = 0;
    if (esp_online() != was_online) { was_online = esp_online(); redraw = 1; }
    {
        static int was_up;
        if (bt_all_up() != was_up) { was_up = bt_all_up(); redraw = 1; plat_log("bt: all services %s", was_up ? "up" : "not up"); }
    }
    if (webradio_redraw() && (screen == SCREEN_RADIO || screen == SCREEN_DASH)) redraw = 1;
    if (carradio_tick(ui.now_ms) && screen == SCREEN_RADIO) redraw = 1;
    {   /* battery notes at 10 % and 5 % (the 2 % countdown is the standby dialog) */
        static int last_warned = 100;
        if (shell.battery_warned != last_warned) {
            if (shell.battery_warned < last_warned && shell.battery_warned >= 5) {
                char t[64];
                snprintf(t, sizeof t, "Akku %d %% \xC2\xB7 bitte laden", shell.battery_percent);
                ui_toast(t);
            }
            last_warned = shell.battery_warned;
            redraw = 1;
        }
    }
    {   /* contacts loading: the bar and the seconds move */
        static unsigned last_pb_sec;
        if (bt.pb_state == 1 && screen == SCREEN_PHONE && (phone_tab == 1) && ui.now_ms / 1000 != last_pb_sec) {
            last_pb_sec = ui.now_ms / 1000; redraw = 1;
        }
    }
    if (toast[0] && (int)(ui.now_ms - toast_until) >= 0) { toast[0] = 0; redraw = 1; }
    if (phone_in_call() != was_call) {
        was_call = phone_in_call();
        if (!was_call) { call_hidden = 0; call_keys_open = 0; dial[0] = 0; }
        call_auto_small = 0;
        redraw = 1;
    }
    /* once a call is connected (or dialling), it shrinks to the pill; a tap on the pill opens it big again */
    if (was_call && !call_auto_small && !bt_ringing()) {
        call_auto_small = 1;
        call_hidden = 1;
        call_keys_open = 0;
        plat_log("call: shown as pill");
        redraw = 1;
    }
    if (was_call) {   /* call timer in the pill and on the call screen */
        static unsigned last_s;
        if (ui.now_ms / 1000 != last_s) { last_s = ui.now_ms / 1000; redraw = 1; }
    }
    redraw |= nav_tick();
    redraw |= kar_tick();
    {   /* the car's fuel note is said once, too */
        static int was_fuel;
        int f = shell_overlay() == OV_FUEL;
        if (f && !was_fuel) hint_say("tank_low");
        was_fuel = f;
    }
    {   /* drive helpers (drive.h) */
        static int was_cold, was_speeding;
        int k, ev, lim = nav_limit();
        {   /* prices came: their average is what a litre costs */
            static int seen_id;
            if (esp.fuel_id && esp.fuel_id != seen_id && !esp.fuel_busy && fuel_asked_kind >= 0) {
                long sum = 0;
                int n = 0;
                seen_id = esp.fuel_id;
                for (k = 0; k < esp.price_count; k++)
                    if (esp.prices[k].open && esp.prices[k].price_milli > 500) { sum += esp.prices[k].price_milli; n++; }
                if (n && abs(settings.price[fuel_asked_kind] - (int)(sum / n)) > 4) {
                    settings.price[fuel_asked_kind] = (int)(sum / n);
                    plat_log("fuel: average %d of %d stations", settings.price[fuel_asked_kind], n);
                    platform_command(CMD_SAVE_SETTINGS);
                }
            }
            /* once per start, two minutes after the ESP32 is there, without being asked */
            {
                static unsigned online_ms;
                if (!live_online() || !ui.pos_valid) online_ms = ui.now_ms;
                else if (!esp.fuel_id && !esp.find_busy && ui.now_ms - online_ms > 120000) fuel_ask();
            }
        }
        ev = dr_hints_tick(ui.now_ms, &ui.car, ui_kmh(), ui.pos_valid ? lim : 0);
        if (settings.ice_off) ev &= ~DR_EV_ICE;
        if (settings.break_off) ev &= ~DR_EV_BREAK;
        if (ev & DR_EV_ICE) {
            char t[48], v[16];
            tenths(v, ui.car.outside_tenths);
            snprintf(t, sizeof t, "Gl\xC3\xA4ttegefahr \xC2\xB7 %s \xC2\xB0" "C au\xC3\x9F" "en", v);
            ui_toast(t);
            ice_until = ui.now_ms + 120000;
            plat_log("drive: ice warning");
        }
        if (ev & DR_EV_BREAK) {
            ui_toast("2 Stunden gefahren \xC2\xB7 Zeit f\xC3\xBCr eine Pause");
            break_until = ui.now_ms + 300000;
            hint_say("break");
            plat_log("drive: break hint");
        }
        if (ev & DR_EV_SPEEDING) plat_log("drive: over the limit %d", lim);
        if (ev) redraw = 1;
        {   /* fuel-saving trainer */
            static int was_hint, was_live;
            int tip = dr_eco_tick(ui.now_ms, &ui.car);
            if (tip) plat_log("eco: tip %d (gear %d rec %d, rpm %d, accel %d)", tip, ui.car.gear, ui.car.gear_rec, ui.car.rpm, ui.car.accel_cms2);
            if (dr_eco.hint != was_hint || dr_eco.live / 5 != was_live / 5) { was_hint = dr_eco.hint; was_live = dr_eco.live; redraw = 1; }
        }
        if (dr_hint.cold != was_cold || dr_hint.speeding != was_speeding) { was_cold = dr_hint.cold; was_speeding = dr_hint.speeding; redraw = 1; }
        if (dr_trip_tick(&ui.car, ui.date_month, ui.date_day, ui.hour, ui.minute, litre_milli(NULL))) {
            const dr_trip_t *t = &dr_trips[0];
            char m[128];
            int n = snprintf(m, sizeof m, "Fahrt: %d km \xC2\xB7 %d min \xC2\xB7 %d,%d l/100 km", t->km, t->minutes,
                             t->cons_tenths / 10, t->cons_tenths % 10);
            if (t->cents > 0) n += snprintf(m + n, sizeof m - n, " \xC2\xB7 ca. %d,%02d \xE2\x82\xAC", t->cents / 100, t->cents % 100);
            if (t->eco >= 0 && n < (int)sizeof m) snprintf(m + n, sizeof m - n, " \xC2\xB7 Eco %d", t->eco);
            ui_toast(m);
            trips_save();
            plat_log("drive: trip %d km %d min", t->km, t->minutes);
            redraw = 1;
        }
        if (dr_places_dirty) places_save();
        {   /* an offered other way, and "keep the old route", run out */
            if (alt_offer.open && (ui.now_ms - alt_offer.at > 30000 || !route.active)) {
                alt_offer.open = 0; redraw = 1;
                if (!route_job_busy) route_pending_drop();
            }
            if (keep_until && ui.now_ms >= keep_until) { keep_until = 0; redraw = 1; }
        }
        {   /* a new route: the fuel chip shows "reicht" for 15 s; the parking offer again */
            static int was_active;
            if (route.active != was_active) {
                was_active = route.active;
                if (route.active) { fuel_ok_until = ui.now_ms + 15000; park_offered = 0; }
            }
        }
    }
    if (offline_done) { offline_collect(); redraw = 1; }
    if (esp.goto_new && !offline_busy) {                    /* the iPhone page sent a destination */
        esp.goto_new = 0;
        plat_log("esp: destination from the iPhone page");
        open_screen(SCREEN_NAVI);
        live_tab = 0; stop_search = 0; live_passenger = 0;
        if (esp.goto_lat != 0 || esp.goto_lon != 0) {
            char t[128];
            live_pick(esp.goto_lat, esp.goto_lon, esp.goto_text[0] ? esp.goto_text : "Ziel vom iPhone");
            snprintf(t, sizeof t, "Ziel vom iPhone: %s", esp.goto_text);
            ui_toast(t);
        } else if (map_loaded()) {
            copy_str(live_query, sizeof live_query, esp.goto_text);
            goto_pending = 1; goto_retried = 0;
            if (!live_offline_find()) { goto_pending = 0; ui_toast("Suche nicht m\xC3\xB6glich"); }
        } else ui_toast("Keine Karte installiert");
        redraw = 1;
    }
    {   /* where the car stands longer: kept on the ESP32 for its iPhone page ("Wo habe ich geparkt?") */
        static unsigned still_since;
        static double sent_lat, sent_lon;
        int kmh = ui.car.speed_valid ? ui.car.speed_tenths / 10 : est_kmh;
        if (!ui.pos_valid || kmh > 3) still_since = 0;
        else if (!still_since) still_since = ui.now_ms | 1;
        else if (ui.now_ms - still_since > 15000 && esp_connected(ui.now_ms)) {
            double dy = (ui.pos_lat - sent_lat) * 111000, dx = (ui.pos_lon - sent_lon) * 111000 * cos(ui.pos_lat * 3.14159265 / 180);
            if (dx * dx + dy * dy > 80 * 80) {
                esp_send_park(ui.pos_lat, ui.pos_lon, ui.hour, ui.minute);
                sent_lat = ui.pos_lat; sent_lon = ui.pos_lon;
                plat_log("esp: parking place sent");
            }
        }
    }
    redraw |= remote_tick();
    if (route_job_done) { nav_route_finish(); redraw = 1; }
    if (route_job_busy && screen == SCREEN_NAVI) {        /* the bar moves */
        static unsigned last_bar;
        if (ui.now_ms - last_bar >= 500) { last_bar = ui.now_ms; redraw = 1; }
    }
    {   /* a status line every 20 s: what the shell believes about GPS, route, music and phone */
        static unsigned last;
        if (ui.now_ms - last > 20000) {
            last = ui.now_ms;
            plat_log("status: screen %d | gps %d %.5f %.5f | map %d draw %u ms | route a%d c%d on%d left %d m | "
                     "music tracks %d scanning %d files %d playing %d cur %d err %d | bt avail %d ready %d hfp %d a2dp %d "
                     "avrcp %d stream %d play %d name \"%s\" paired %d",
                     screen, ui.pos_valid, ui.pos_lat, ui.pos_lon, map_loaded(), map_last_draw_ms(),
                     route.active, route.calculating, route.on_route, route.left_m,
                     pl.track_count, pl.scanning, pl.scanned_files, pl.playing, pl.current, pl.error,
                     bt.available, bt.ready, bt.hfp, bt.a2dp, bt.avrcp, bt.streaming, bt.play_state, bt.name, bt.paired_count);
        }
    }
    return redraw;
}

/* Resistive panel: when the finger lifts, the pressure drops and the last sample often jumps by
 * 10-30 px. A tap therefore counts for the button it started on as long as the finger did not
 * travel far, instead of requiring the release point to hit the same button. */
static int down_x, down_y;
#define TAP_TRAVEL 28

int ui_touch_down(int x, int y)
{
    int id, k, was_coarse = touchfix_coarse();
    if (touchfix_down(x) != was_coarse) plat_log("touch: x is %s now", was_coarse ? "exact again" : "coarse (79 px steps)");
    id = hit(x, y);
    ui.touch_ms = map_now_ms();
    touch_x = x; touch_y = y;
    down_x = x; down_y = y;
    ts_n = 0; touch_sample(x, y);
    drag_list = NULL; dragging = 0;
    for (k = 0; k < list_area_count; k++)
        if (x >= list_areas[k].x && x < list_areas[k].x + list_areas[k].w &&
            y >= list_areas[k].y && y < list_areas[k].y + list_areas[k].h &&
            !(id >= ID_LETTER && id < ID_LETTER + 128) && !(id >= ID_FORGET && id < ID_FORGET + 16))
            drag_list = list_areas[k].l;
    drag_y0 = y;
    if (drag_list) drag_scroll0 = drag_list->scroll;
    nav_pan = screen == SCREEN_NAVI && x >= DOCK_W && !id;
    if (nav_pan) {
        nav_pan_x0 = x; nav_pan_y0 = y; nav_pan_moved = 0;
        map_from_screen(&nav_view, nav_view.x + nav_view.w / 2.0f, GFX_H / 2.0f, &nav_pan_cx0, &nav_pan_cy0);
    }
    if (id == pressed) return 0;
    pressed = id;
    return 1;
}

int ui_touch_move(int x, int y)
{
    touch_x = x; touch_y = y;
    touch_sample(x, y);
    touchfix_move(x);
    if (nav_pan) {
        if (!nav_pan_moved && abs(x - nav_pan_x0) + abs(y - nav_pan_y0) < 8) return 0;
        nav_pan_moved = 1;
        nav_follow = 0;
        nav_cx = nav_pan_cx0 - (x - nav_pan_x0) * nav_view.mpp;
        nav_cy = nav_pan_cy0 + (y - nav_pan_y0) * nav_view.mpp;
        return 1;
    }
    if (!drag_list) return 0;
    if (!dragging && (y - drag_y0 > 8 || drag_y0 - y > 8)) {
        dragging = 1;
        pressed = 0;                    /* a drag is not a tap */
    }
    if (dragging) {
        float before = drag_list->scroll;
        drag_list->scroll = drag_scroll0 - (y - drag_y0);
        list_clamp(drag_list);
        return drag_list->scroll != before || 1;
    }
    return 0;
}

static void show(int cmd, const char *what)
{
    char t[96];
    if (!platform_command(cmd)) {
        sprintf(t, "%s l\xC3\xA4uft gerade nicht", what);
        ui_toast(t);
    }
}

static void open_screen(int s)
{
    if (((s == SCREEN_MEDIA || s == SCREEN_KARAOKE) && settings.radio_last) || (s == SCREEN_RADIO && !settings.radio_last)) {
        settings.radio_last = s == SCREEN_RADIO;          /* the one used last has the second place in the dock */
        platform_command(CMD_SAVE_SETTINGS);
    }
    if (s != screen) plat_log("screen %d -> %d", screen, s);
    screen = s;
    confirm_forget = -1;
}

static void dial_number(const char *number)
{
    if (!phone_connected()) { ui_toast("Kein Telefon verbunden"); return; }
    bt_dial(number);
    call_hidden = 0;
}

static void radio_command(int command, int position)
{
    if (!carradio_command(command, position, map_now_ms()) && !carradio_tuner()) ui_toast("Erst UKW, MW oder DAB w\xC3\xA4hlen");
}

static void tap_row(int row)
{
    switch (screen) {
    case SCREEN_LIBRARY:
        if (lib_tab == 0) {
            int a = lib_artist >= 0 ? artist_album(lib_artist, row) : row;
            if (a >= 0) { album_open = a; list_album.scroll = 0; open_screen(SCREEN_ALBUM); }
        } else if (lib_tab == 1) {
            lib_artist = row; lib_tab = 0; list_lib.scroll = 0;
        } else {
            player_play_list(pl.by_title, pl.track_count, row);
            open_screen(SCREEN_MEDIA);
        }
        break;
    case SCREEN_ALBUM:
        player_play_album(album_open, row);
        open_screen(SCREEN_MEDIA);
        break;
    case SCREEN_PHONE:
        if (phone_tab == 0 && row < bt.log_count) ask_dial(bt.log[row].name, bt.log[row].number);
        else if (phone_tab == 1 && row < bt.contact_count) {
            if (bt.contacts[row].count == 1) ask_dial(bt.contacts[row].name, bt.contacts[row].number[0]);
            else { contact_open = row; open_screen(SCREEN_CONTACT); }
        }
        break;
    case SCREEN_RADIO:
        if (row < car_radio.count) radio_command(CR_SELECT, car_radio.station[row].pos);
        break;
    case SCREEN_CONTACT:
        if (contact_open < bt.contact_count && row < bt.contacts[contact_open].count)
            ask_dial(bt.contacts[contact_open].name, bt.contacts[contact_open].number[row]);
        break;
    case SCREEN_DEVICES:
        if (row < bt.paired_count && bt.paired[row].module) {
            /* the ESP32 is no phone: a tap turns the module on, the shell connects it (espbt.h) */
            if (strcmp(settings.esp_port, "bt")) {
                strcpy(settings.esp_port, "bt");
                platform_command(CMD_SAVE_SETTINGS); platform_command(CMD_ESP_MODE);
            }
            ui_toast("Datenmodul verbindet sich\xE2\x80\xA6");
        } else if (row < bt.paired_count && !bt.paired[row].connected) {
            int switching = phone_connected();
            plat_log("devices: connect %d (%s)%s", row, bt.paired[row].name, switching ? ", switching" : "");
            bt_connect_paired(row);
            ui_toast(switching ? "Wechselt das Ger\xC3\xA4t\xE2\x80\xA6" : "Verbindet\xE2\x80\xA6");
        }
        confirm_forget = -1;
        break;
    case SCREEN_PAIR:
        if (row < bt.found_count && bt_found_is_module(row)) {
            /* the ESP32: remember its address, so it stays the data module even without its name */
            strcpy(settings.esp_addr, bt.found[row].addr);
            strcpy(bt.module_addr, settings.esp_addr);
            if (strcmp(settings.esp_port, "bt")) { strcpy(settings.esp_port, "bt"); platform_command(CMD_ESP_MODE); }
            platform_command(CMD_SAVE_SETTINGS);
            plat_log("esp32: this device is the data module now");
            bt_pair_found(row);
            ui_toast("ESP32 wird gekoppelt\xE2\x80\xA6 Code best\xC3\xA4tigen");
        } else {
            bt_pair_found(row);
            ui_toast("Koppeln\xE2\x80\xA6 am Telefon best\xC3\xA4tigen");
        }
        break;
    case SCREEN_LIVE:
        if (live_tab == 0 && row < esp.hit_count) live_pick(esp.hits[row].lat, esp.hits[row].lon, esp.hits[row].name);
        else if (live_tab == 2 && row < esp.price_count) live_pick(esp.prices[row].lat, esp.prices[row].lon, esp.prices[row].name);
        break;
    case SCREEN_SETUP:
        if (setup_group < 0) {                         /* overview: open a group */
            if (row == G_ESP) open_screen(SCREEN_ESP);
            else if (row < G_COUNT) { setup_group = row; list_setup.scroll = 0; }
            break;
        }
        if (row >= group_rows(setup_group)) break;
        row = set_groups[setup_group].rows[row];
        switch (row) {
        case SET_VOICE: settings.voice_on = !settings.voice_on; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_CAMS:
            settings.cam_warn = !settings.cam_warn;
            plat_log("speed-camera warning %s", settings.cam_warn ? "on" : "off");
            if (settings.voice_on) voice_say(settings.cam_warn ? "cam_on" : "cam_off", 1);
            platform_command(CMD_SAVE_SETTINGS);
            break;
        case SET_ECO: settings.eco_off = !settings.eco_off; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_SPEEDWARN: settings.speed_warn_off = !settings.speed_warn_off; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_AVOID_MW: settings.avoid_motorway = !settings.avoid_motorway; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_THEME:
            settings.theme = (settings.theme + 1) % 3;
            platform_command(CMD_SAVE_SETTINGS);
            ui_toast(settings.theme == 1 ? "Immer hell" : settings.theme == 2 ? "Immer dunkel" : "Automatisch hell / dunkel");
            break;
        case SET_ECO_ROUTE: settings.eco_route = !settings.eco_route; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_NIGHT: settings.night_off = !settings.night_off; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_BREAK: settings.break_off = !settings.break_off; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_ICE: settings.ice_off = !settings.ice_off; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_ETA_RESET:
            settings.eta[0] = settings.eta[1] = settings.eta[2] = 1000;
            route_factors_set(settings.eta);
            platform_command(CMD_SAVE_SETTINGS);
            ui_toast("Fahrzeiten zur\xC3\xBC" "ckgesetzt");
            break;
        case SET_TRIPS_CLEAR:
            if (ui.now_ms < trips_clear_until) {
                dr_trip_count = 0; trips_save(); trips_clear_until = 0;
                ui_toast("Fahrtenbuch geleert");
                plat_log("drive: trip log cleared");
            } else trips_clear_until = ui.now_ms + 4000;
            break;
        case SET_MIC: case SET_MIC_NS:
            if (row == SET_MIC) settings.mic_level = (settings.mic_level + 1) & 3; else settings.mic_ns = (settings.mic_ns + 1) & 3;
            platform_command(CMD_SAVE_SETTINGS);
            if (phone_connected()) btp_mic_apply(1);   /* during a call: the other side hears it at once */
            break;
        case SET_RECONNECT: settings.auto_reconnect = !settings.auto_reconnect; bt.reconnect_enabled = settings.auto_reconnect; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_NAMES: settings.name_swap = !settings.name_swap; bt_name_swap = settings.name_swap; platform_command(CMD_SAVE_SETTINGS);
            if (bt_connected()) { bt.pb_state = 0; bt_load_phonebook(0); } break;
        case SET_RESUME: settings.resume_music = !settings.resume_music; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_NAVI: settings.use_navit = !settings.use_navit; platform_command(CMD_SAVE_SETTINGS); break;
        case SET_RESCAN: player_scan_start(); ui_toast("Musik wird neu eingelesen"); break;
        case SET_DIAG:
            if (platform_command(ui.diagnostics ? CMD_DIAGNOSTICS_OFF : CMD_DIAGNOSTICS_ON)) ui.diagnostics = !ui.diagnostics;
            else ui_toast("Diagnose-Datei l\xC3\xA4sst sich nicht anlegen");
            break;
        case SET_SEAT: open_screen(SCREEN_DASH); if (shell.active) shell_standby_now(); else platform_command(CMD_EXIT); break;
        }
        break;
    }
}

static void web_key(int key)
{
    int c = wr.channel;
    if (key == ID_PLAY || key == ID_WEB_PLAY) { if (wr.wanted) { webradio_stop(); return; } }
    else c = (c + (key == ID_NEXT ? 1 : WR_CHANNELS - 1)) % WR_CHANNELS;
    if (key >= ID_WEB0 && key < ID_WEB0 + WR_CHANNELS) c = key - ID_WEB0;
    webradio_play(c);
    if (settings.radio_channel != c) { settings.radio_channel = c; platform_command(CMD_SAVE_SETTINGS); }
}

static void music_key(int key)
{
    if (screen == SCREEN_DASH && ui_web_first()) { web_key(key); return; }
    if (key == ID_PLAY) webradio_stop();
    if (music_bt) {
        if (key == ID_PLAY) bt_music_key(bt.play_state == 1 ? BT_KEY_PAUSE : BT_KEY_PLAY);
        else if (key == ID_NEXT) bt_music_key(BT_KEY_NEXT);
        else if (key == ID_PREV) bt_music_key(BT_KEY_PREV);
        if (!bt.a2dp) ui_toast("Kein Telefon f\xC3\xBCr Musik verbunden");
        return;
    }
    if (key == ID_PLAY) {
        if (pl.current < 0 && !pl.track_count) { ui_toast(pl.scanning ? "SD-Karte wird noch gelesen" : "Keine Musik auf der SD-Karte"); return; }
        player_toggle();
    } else if (key == ID_NEXT) player_next();
    else if (key == ID_PREV) player_prev();
}

static void nav_end_all(void)
{
    resume_dest.on = 0; stop_q_n = 0; alt_offer.open = 0; keep_until = 0;
    if (settings.voice_on && !route.arrived) voice_say_any("end", 1);
    nav_learned_save(1); route_clear(); if (route_job_busy) { route_abort(1); route.calculating = 0; } nav_end_open = 0; esp_set_destination(0, 0, 0);
}

/* ---- the iPhone page as a remote control ($KEY), and what it shows ($FAV, $INFO) */
static int remote_tick(void)
{
    static unsigned last, asked, seen_key;
    static int seen_now, was_streaming;
    char key[12], arg[48];
    int did = 0, k, live = bt_answers(ui.now_ms);
    while (esp_take_key(key, arg, sizeof arg)) {
        plat_log("esp: remote key \"%s\"", key);
        did = 1;
        if (!strcmp(key, "play")) music_key(ID_PLAY);
        else if (!strcmp(key, "next")) music_key(ID_NEXT);
        else if (!strcmp(key, "prev")) music_key(ID_PREV);
        else if (!strcmp(key, "stop")) { if (route.active || route_job_busy) { nav_end_all(); ui_toast("Route vom iPhone beendet"); } }
        else if (!strcmp(key, "voice")) { settings.voice_on = !settings.voice_on; platform_command(CMD_SAVE_SETTINGS); ui_toast(settings.voice_on ? "Ansagen an" : "Ansagen aus"); }
        else if (!strcmp(key, "map")) open_screen(SCREEN_NAVI);
        else if (!strcmp(key, "media")) open_screen(SCREEN_MEDIA);
        else if (!strcmp(key, "home")) open_screen(SCREEN_DASH);
        else if (!strcmp(key, "fav")) {
            for (k = 0; k < dr_place_count; k++)
                if (dr_places[k].fav && arg[0] && !strncmp(dr_places[k].name, arg, strlen(arg))) {
                    open_screen(SCREEN_NAVI);
                    live_tab = 0; stop_search = 0; live_passenger = 0;
                    place_go(k);
                    break;
                }
        }
    }
    /* the phone does not answer itself: state and time from Spotify, asked again every 30 s, 2.5 s after a key and 2 s after
     * the sound started again (a new song) */
    if (bt.streaming != was_streaming) { was_streaming = bt.streaming; if (was_streaming) asked = ui.now_ms - 28000; }
    if (music_bt && bt.a2dp && !live && esp_connected(ui.now_ms) && (screen == SCREEN_MEDIA || screen == SCREEN_DASH || screen == SCREEN_KARAOKE)) {
        int after_key = bt.key_ms != seen_key && ui.now_ms - bt.key_ms > 2500;
        if (after_key || ui.now_ms - asked > 30000) { if (after_key) seen_key = bt.key_ms; asked = ui.now_ms; esp_ask_music(); }
    }
    if (esp.now_no != seen_now) {
        seen_now = esp.now_no;
        if (music_bt && !live) { bt_on_play_other(esp.now_playing ? 1 : 2, esp.now_pos_ms, esp.now_len_ms); did = 1; }
    }
    if (did || ui.now_ms - last > 5000) {
        const char *names[6];
        char at[8] = "";
        int n = 0;
        last = ui.now_ms;
        for (k = 0; k < dr_place_count && n < 6; k++) if (dr_places[k].fav) names[n++] = dr_places[k].name;
        if (route.active) { int am = nav_arrival_minute(); sprintf(at, "%d:%02d", am / 60 % 24, am % 60); }
        {
            np_t np = now_playing();
            esp_send_favs(names, n);
            esp_send_info(route.active ? route.dest_name : "", at, route.active ? (route.left_m + 500) / 1000 : 0, music_playing(), np.title, settings.voice_on);
        }
    }
    return did;
}

/* a key on the steering wheel (drive.h DR_KEY_*), from the platform. The wheel and the volume keys stay as the car
 * has them: the radio turns the volume itself; next / previous only matter while our music or the web radio plays. */
void ui_wheel(int key)
{
    plat_log("wheel: key %d (code 0x%02X)", key, dr_wheel_last_code);
    if (key == DR_KEY_VOICE) { siri_toggle(); return; }
    if (key == DR_KEY_PHONE) {
        if (bt_ringing()) bt_answer();
        else if (phone_in_call()) bt_hangup();
        return;
    }
    if (key == DR_KEY_NEXT || key == DR_KEY_PREV) {
        int id = key == DR_KEY_NEXT ? ID_NEXT : ID_PREV;
        if (ui_web_first() && wr.wanted) web_key(id);
        else if (music_playing()) music_key(id);
    }
}

int ui_touch_up(int x, int y)
{
    int id, was = pressed;
    ui.touch_ms = map_now_ms();
    touch_sample(x, y);
    if (was && !dragging && !nav_pan) {                  /* all samples together say what was meant */
        int mx = x, my = y, voted = touch_vote(&mx, &my);
        if (voted < 0) {
            plat_log("touch: unsure, dropped (%d samples, first %d,%d, mean %d,%d, button at the start %d)", ts_n, down_x, down_y, mx, my, was);
            pressed = 0;
            ui_toast("Nicht sicher erkannt Â· bitte nochmal tippen");
            return 1;
        }
        if (voted != was) plat_log("touch: %d instead of %d, %d samples, first %d,%d, mean %d,%d", voted, was, ts_n, down_x, down_y, mx, my);
        was = voted;
        x = mx; y = my;
        id = was;
        down_x = x; down_y = y;
    } else id = hit(x, y);
    touch_x = x; touch_y = y;
    pressed = 0;
    if (nav_pan) {
        nav_pan = 0;
        if (!nav_pan_moved) {             /* a tap on the map: two quick ones zoom in */
            unsigned now = map_now_ms();
            nav_ctrl_until = now + NAV_CTRL_MS;    /* and the zoom buttons come up */
            if (now - nav_last_tap < 400) { nav_zoom(1); nav_last_tap = 0; return 1; }
            nav_last_tap = now;
        }
        return 1;
    }
    if (dragging) { dragging = 0; drag_list = NULL; return 1; }
    drag_list = NULL;
    if (was && id != was) {
        if (abs(x - down_x) + abs(y - down_y) > TAP_TRAVEL) return 1;   /* slid off: no tap */
        plat_log("tap kept: release at %d,%d moved from %d,%d", x, y, down_x, down_y);
        id = was;
    }
    if (!was) return 0;
    plat_log("tap %d at %d,%d on screen %d", id, x, y, screen);

    if (id >= ID_ROW) { tap_row(id - ID_ROW); return 1; }
    if (id >= ID_PLACE0 && id < ID_PLACE0 + DR_PLACES) { place_go(id - ID_PLACE0); return 1; }
    if (id >= ID_FORGET && id < ID_FORGET + BT_MAX_PAIRED) { confirm_forget = id - ID_FORGET; return 1; }
    if (id >= ID_LETTER && id < ID_LETTER + 128) {
        letter_show(bt_contact_index_for_letter((char)(id - ID_LETTER)));
        letters_open = 0;
        return 1;
    }
    if (id >= ID_PHONE_TAB0 && id < ID_PHONE_TAB0 + 3) {
        phone_tab = phone_tabs[id - ID_PHONE_TAB0];
        letters_open = 0;
        if (phone_tab == 0) bt_load_calllog(0);
        if (phone_tab == 1) bt_load_phonebook(0);
        return 1;
    }
    if (id >= ID_KB && id < ID_KB + 60) return live_key(id - ID_KB);
    if (id >= ID_KEY0 && id < ID_KEY0 + 12) {
        size_t n = strlen(dial);
        if (call_view()) bt_dtmf(keys[id - ID_KEY0][0]);
        if (n + 1 < sizeof dial) { dial[n] = keys[id - ID_KEY0][0]; dial[n + 1] = 0; }
        return 1;
    }

    switch (id) {
    case ID_DOCK_HOME:  open_screen(screen == SCREEN_DASH ? SCREEN_HOME : SCREEN_DASH); break;
    case ID_DOCK_MEDIA: open_screen(settings.radio_last ? SCREEN_RADIO : SCREEN_MEDIA); break;
    case ID_CARD_MEDIA: open_screen(ui_web_first() ? SCREEN_RADIO : SCREEN_MEDIA); break;
    case ID_TILE_MEDIA: open_screen(SCREEN_MEDIA); break;
    case ID_DOCK_PHONE: case ID_TILE_PHONE: case ID_CARD_PHONE:
        open_screen(SCREEN_PHONE);
        if (bt_connected()) { bt_load_phonebook(0); bt_load_calllog(0); }
        break;
    case ID_DOCK_CALL:  call_hidden = 0; break;
    case ID_LETTERS_OPEN: letters_open = 1; break;
    case ID_LETTERS_CLOSE: letters_open = 0; break;
    case ID_LETTERS_PREV: letter_step(-1); break;
    case ID_LETTERS_NEXT: letter_step(1); break;
    case ID_TRIP_FUEL:
        settings.fuel_kind = (settings.fuel_kind + 1) % 3;
        fuel_kind = fuel_ids[settings.fuel_kind];
        platform_command(CMD_SAVE_SETTINGS);
        break;
    case ID_TILE_LIVE:  open_screen(SCREEN_LIVE); break;
    case ID_LIVE_TAB0: case ID_LIVE_TAB1: case ID_LIVE_TAB2:
        live_tab = id - ID_LIVE_TAB0;
        list_live.scroll = 0;
        if (live_tab == 2 && live_online() && (!esp.fuel_id || ui.now_ms - fuel_asked_ms > 600000)) fuel_ask();   /* prices of a while ago are from elsewhere */
        break;
    case ID_LIVE_FIELD: live_editing = 1; break;
    case ID_LIVE_CLEAR: live_query[0] = 0; esp.hit_count = 0; esp.find_busy = 0; esp.error[0] = 0; esp.find_id = 0; live_editing = 1; break;
    case ID_FUEL0: case ID_FUEL1: case ID_FUEL2: case ID_FUEL_REFRESH:
        if (id != ID_FUEL_REFRESH) fuel_kind = id - ID_FUEL0;
        list_live.scroll = 0;
        if (live_online()) fuel_ask();
        else ui_toast("Preise brauchen das ESP32-Modem mit Internet");
        break;
    case ID_TILE_CAR:   case ID_CARD_CAR: open_screen(SCREEN_CAR); break;
    case ID_TILE_DEVICES: case ID_OPEN_DEVICES: open_screen(SCREEN_DEVICES); break;
    case ID_TILE_SETUP: setup_group = -1; open_screen(SCREEN_SETUP); break;
    case ID_TILE_RADIO: open_screen(SCREEN_RADIO); break;
    case ID_TILE_KARAOKE: open_screen(SCREEN_KARAOKE); kar.ctrl_until = 0; kar_tick(); break;
    case ID_KAR_TAP: kar.ctrl_until = (int)(kar.ctrl_until - ui.now_ms) > 0 ? ui.now_ms : ui.now_ms + 7000; break;
    case ID_KAR_BAR: kar.ctrl_until = ui.now_ms + 7000; break;
    case ID_KAR_EARLY: case ID_KAR_LATE:       /* Bluetooth sound is late by a bit, and not every text is exact */
        settings.lyric_ms += id == ID_KAR_EARLY ? 200 : -200;
        if (settings.lyric_ms > 3000) settings.lyric_ms = 3000;
        if (settings.lyric_ms < -3000) settings.lyric_ms = -3000;
        kar.ctrl_until = ui.now_ms + 7000;
        platform_command(CMD_SAVE_SETTINGS);
        break;
    case ID_TILE_SEAT:  if (shell.active) break; open_screen(SCREEN_DASH); platform_command(CMD_EXIT); break;
    case ID_DOCK_NAVI:  case ID_TILE_NAVI:
        plat_log("navi button: map %d, use_navit %d, gps %d", map_loaded(), settings.use_navit, ui.pos_valid);
        if (map_loaded() && !(settings.use_navit && platform_command(CMD_HAVE_NAVIT))) open_screen(SCREEN_NAVI);
        else if (settings.use_navit && platform_command(CMD_HAVE_NAVIT)) {
            if (!platform_command(CMD_START_NAVIT)) ui_toast("Navit startet nicht");
        } else
            show(CMD_SHOW_NAVIGATION, "Die Navigation");
        break;
    case ID_NAV_SEARCH:                  /* places first; the keyboard after a tap on the field */
        open_screen(SCREEN_LIVE); live_tab = 0; live_passenger = 0; stop_search = 0;
        live_editing = !dr_place_count;
        live_query[0] = 0; esp.hit_count = 0; list_live.scroll = 0;
        break;
    case ID_NAV_SUGGEST: { int k = dr_suggest(ui.hour); if (k >= 0) { live_tab = 0; place_go(k); } break; }
    case ID_PASSENGER: live_passenger = 1; break;
    case ID_NAV_FUEL:
        open_screen(SCREEN_LIVE); live_tab = 2; live_editing = 0; stop_search = 1; list_live.scroll = 0;
        if (live_online()) fuel_ask(); else ui_toast("Tankstellen brauchen das ESP32 mit Internet");
        break;
    case ID_NAV_PARK: case ID_NAV_BREAK:
        if (!live_online()) { ui_toast("Die Suche braucht das ESP32 mit Internet"); break; }
        if (id == ID_NAV_PARK) park_offered = 1; else break_until = 0;
        open_screen(SCREEN_LIVE); live_tab = 0; live_editing = 0; list_live.scroll = 0;
        stop_search = id == ID_NAV_BREAK;      /* after a break the drive goes on; after parking it is over */
        snprintf(live_query, sizeof live_query, "%s", id == ID_NAV_PARK ? "Parkplatz" : "Rastplatz");
        esp_find(live_query);
        break;
    case ID_NAV_RESUME:
        if (resume_dest.on) {
            stop_t g = stop_q_n ? stop_q[0] : resume_dest;
            if (stop_q_n) { stop_q_n--; memmove(stop_q, stop_q + 1, stop_q_n * sizeof *stop_q); }
            else resume_dest.on = 0;
            ui.dest_lat = g.lat; ui.dest_lon = g.lon;
            snprintf(ui.dest_name, sizeof ui.dest_name, "%s", g.name);
            esp_set_destination(1, g.lat, g.lon);
            nav_start_route(g.lat, g.lon, g.name);
        }
        break;
    case ID_LIM_SIGN: lim_pick_until = ui.now_ms < lim_pick_until ? 0 : ui.now_ms + 8000; break;
    case ID_NAV_STOP:                    /* a stop on the way: search, the destination waits */
        nav_end_open = 0;
        open_screen(SCREEN_LIVE); live_tab = 0; live_passenger = 0; stop_search = 1;
        live_editing = !dr_place_count;
        live_query[0] = 0; esp.hit_count = 0; list_live.scroll = 0;
        break;
    case ID_NAV_ALT: nav_end_open = 0; nav_alternative(); break;
    case ID_ALT_TAKE: alt_take(); break;
    case ID_ALT_KEEP: alt_offer.open = 0; if (!route_job_busy) route_pending_drop(); break;
    case ID_NAV_KEEP:
        keep_until = 0;
        if (!route_job_busy && route_revert() == 0) {
            double x, y;
            nav_position(&x, &y);
            route.reroutes++; voice_man = -1;
            route_update(x, y, 0, -1, &to_h);
            nav_traffic = nav_find_traffic();
            ui_toast("Alte Route bleibt");
            plat_log("route: detour declined, old route back");
        } else ui_toast("Geht nicht mehr");
        break;
    case ID_SIRI: siri_toggle(); break;
    default:
        if (id >= ID_LIM0 && id < ID_LIM0 + 8) {
            int v = lim_choices[id - ID_LIM0];
            lim_pick_until = 0;
            lim_fix_set(v);
            if (v) { char t[48]; sprintf(t, "Hier gilt jetzt %d (gemerkt)", v); ui_toast(t); }
            else ui_toast("Wieder wie in der Karte");
            return 1;
        }
        break;
    case ID_NAV_CANCEL:
        plat_log("route: calculation cancelled by user");
        route_abort(1); route_next_set = 0; route.calculating = 0; route.active = 0; calc_shown = 0;
        esp_set_destination(0, 0, 0);
        break;
    case ID_NAV_BAR: nav_end_open = !nav_end_open; break;
    case ID_NAV_END: plat_log("navigation ended by user"); nav_end_all(); break;
    case ID_NAV_ZOOM_IN: nav_zoom(1); nav_ctrl_until = map_now_ms() + NAV_CTRL_MS; break;
    case ID_NAV_ZOOM_OUT: nav_zoom(0); nav_ctrl_until = map_now_ms() + NAV_CTRL_MS; break;
    case ID_NAV_CENTER: nav_follow = 1; nav_manual_zoom = 0; nav_cx = 0; break;
    case ID_NAV_3D: nav_3d = !nav_3d; nav_ctrl_until = map_now_ms() + NAV_CTRL_MS; break;
    case ID_RADIO_TAB0: case ID_RADIO_TAB1: settings.radio_tab = id - ID_RADIO_TAB0; platform_command(CMD_SAVE_SETTINGS); break;
    case ID_RADIO_FM: case ID_RADIO_AM: case ID_RADIO_DAB: plat_car_source(CR_FM + id - ID_RADIO_FM); break;
    case ID_RADIO_PREV: radio_command(CR_PREV, 0); break;
    case ID_RADIO_NEXT: radio_command(CR_NEXT, 0); break;
    case ID_RADIO_DOWN: radio_command(CR_STEP_DOWN, 0); break;
    case ID_RADIO_UP: radio_command(CR_STEP_UP, 0); break;
    case ID_WEB0: case ID_WEB1: case ID_WEB2: case ID_WEB_PLAY: web_key(id); break;

    case ID_PLAY: case ID_NEXT: case ID_PREV: music_key(id); break;
    case ID_SHUFFLE: player_toggle_shuffle(); break;
    case ID_REPEAT:  player_cycle_repeat(); break;
    case ID_SHUFFLE_ALL: player_play_all_shuffled(); break;
    case ID_SEEK: {
        player_seek_fraction((x - DASH_X) / DASH_W);
        break;
    }
    case ID_TAB0: case ID_TAB1: case ID_TAB2:
        if (screen == SCREEN_LIBRARY) { lib_tab = id - ID_TAB0; lib_artist = -1; list_lib.scroll = 0; }
        break;
    case ID_BACK:
        if (screen == SCREEN_ALBUM) open_screen(SCREEN_LIBRARY);
        else if (screen == SCREEN_LIBRARY) {
            if (lib_artist >= 0) { lib_artist = -1; lib_tab = 1; } else open_screen(SCREEN_MEDIA);
        } else if (screen == SCREEN_CONTACT) open_screen(SCREEN_PHONE);
        else if (screen == SCREEN_PAIR) { if (bt.searching) bt_search(0); open_screen(SCREEN_DEVICES); }
        else if (screen == SCREEN_ESP) { setup_group = -1; open_screen(SCREEN_SETUP); }
        else if (screen == SCREEN_SETUP && setup_group >= 0) setup_group = -1;
        else open_screen(SCREEN_DASH);
        break;
    case ID_ALBUM_PLAY: player_play_album(album_open, 0); open_screen(SCREEN_MEDIA); break;
    case ID_ALBUM_SHUFFLE:
        if (!pl.shuffle) player_toggle_shuffle();
        player_play_album(album_open, 0); open_screen(SCREEN_MEDIA); break;
    case ID_PAGE_NOW:  car_page = 0; break;
    case ID_PAGE_TRIP: car_page = 1; break;
    case ID_PAGE_LOG:  car_page = 2; break;
    case ID_PAGE_ECO:  car_page = 3; break;

    case ID_ANSWER:  bt_answer(); break;
    case ID_REJECT:  bt_reject(); break;
    case ID_HANGUP:  bt_hangup(); call_keys_open = 0; break;
    case ID_MUTE:    bt_toggle_mute(); break;
    case ID_PRIVATE: bt_toggle_private(); break;
    case ID_KEYS:    call_keys_open = !call_keys_open; dial[0] = 0; break;
    case ID_HIDE_CALL: call_hidden = 1; break;
    case ID_DIAL_CALL:
        if (dial[0]) ask_dial(NULL, dial);
        else if (bt.log_count) { strncpy(dial, bt.log[0].number, sizeof dial - 1); dial[sizeof dial - 1] = 0; }
        break;
    case ID_DIAL_DEL: if (dial[0]) dial[strlen(dial) - 1] = 0; break;
    case ID_RELOAD_PB: plat_log("contacts: reload tapped"); bt_load_phonebook(1); break;

    case ID_DISCONNECT: bt_disconnect(); ui_toast("Getrennt \xC2\xB7 verbindet erst wieder auf Tippen"); break;
    case ID_ESP_RECONNECT:
    case ID_ESP_RESET:
    case ID_ESP_ONOFF: esp_action(id); break;
    case ID_PAIR_NEW: open_screen(SCREEN_PAIR); bt_set_visible(1); bt_search(1); list_found.scroll = 0; break;
    case ID_SEARCH: bt_search(!bt.searching); break;
    case ID_VISIBLE: bt_set_visible(!bt.visible); break;
    case ID_CALL_NO: ask_call.open = 0; plat_log("call: not wanted"); break;
    case ID_CALL_YES:
        if (map_now_ms() - ask_call.at < 600) break;          /* the same wrong touch twice: no */
        ask_call.open = 0;
        dial[0] = 0;
        plat_log("call: confirmed");
        dial_number(ask_call.number);
        break;
    case ID_STANDBY_STAY: shell_standby_cancel(); break;
    case ID_POWER_OFF: shell_standby_cancel(); shp_power_off(); break;
    case ID_PARK_CLOSE: carpop_park_close(); shell_tick(ui.now_ms); break;
    case ID_TA_STOP: carpop_ta_stop(); shell_tick(ui.now_ms); break;
    case ID_CLOCK_OFF: shell_clock_off(); shell_tick(ui.now_ms); break;
    case ID_FUEL_LATER: shell_fuel_done(); shell_tick(ui.now_ms); break;
    case ID_FUEL_FIND:
        shell_fuel_done(); shell_tick(ui.now_ms);
        open_screen(SCREEN_LIVE); live_tab = 2; live_editing = 0;
        if (live_online()) fuel_ask(); else ui_toast("Keine Verbindung zum ESP32");
        break;
    case ID_STANDBY_NOW: shell_standby_now(); break;
    case ID_PAIR_OK: bt_pair_reply(1); break;
    case ID_PAIR_NO: bt_pair_reply(0); break;
    case ID_FORGET_OK:
        if (confirm_forget >= 0 && confirm_forget < bt.paired_count) {
            plat_log("devices: remove %d (%s)%s", confirm_forget, bt.paired[confirm_forget].name,
                     bt.paired[confirm_forget].connected ? ", was connected" : "");
            bt_forget(confirm_forget);
            ui_toast("Ger\xC3\xA4t getrennt und entfernt \xC2\xB7 am Telefon auch l\xC3\xB6schen");
        }
        confirm_forget = -1;
        break;
    case ID_FORGET_NO: confirm_forget = -1; break;
    }
    return 1;
}
