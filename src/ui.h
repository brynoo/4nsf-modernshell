/* ui - screens of the shell. Platform-independent: draws into gfx_fb, takes taps. */
#ifndef UI_H
#define UI_H

/* Vehicle values, decoded from the unit's shared memory (car.c). valid = 0: not sent (yet). */
typedef struct {
    int docked;                      /* radio handshake (0xF001) seen: the unit sits in the car */
    int ignition_valid, ignition;
    int rpm_valid, rpm;
    int coolant_valid, coolant_c;
    int oil_valid, oil_c;
    int speed_valid, speed_tenths;   /* km/h x 10 */
    int outside_valid, outside_tenths;
    int doors_valid, doors;          /* bit 0 driver, 1 passenger, 2 rear left, 3 rear right, 4 bonnet, 5 boot */
    int now_valid, consumption_now_tenths, range_km;
    int trip_valid, consumption_avg_tenths, trip_km, trip_min, trip_avg_speed;
    int fuel_valid, low_fuel;
    int cons_unit;                   /* of consumption_now: 1 l/100km, 8 l/h (standing), 0 none (can-signals.md 3.6) */
    int gear_valid, gear, gear_rec;  /* 0x369: gear now and the one the car recommends (0 = no recommendation) */
    int accel_valid, accel_cms2;     /* 0x367: longitudinal acceleration in cm/s^2 */
} car_t;

/* what the car wants shown at once (carpop.c) */
typedef struct {
    int park, park_front;            /* parking picture wanted; sensors at the front too */
    int front[4], rear[4];           /* left to right; 255 = nothing near */
    int ta;                          /* traffic announcement running */
    char ta_text[16];
} pop_t;

/* What the screens show. Filled by the platform layer; the preview fills it with sample values. */
typedef struct {
    int hour, minute;
    char temp_text[24];              /* outside temperature as the unit formats it ("" = unknown) */

    /* phone, from the phone app's state broadcast (AppCom message 4) */
    int phone_state;                 /* 0 unknown, 1 none, 2/6 idle, 3/7 incoming, 4/8 outgoing, 5/9 call */
    char phone_name[48];             /* "" = unknown */

    /* media */
    int media_source;                /* -1 none, 0 SD, 2 AUX, 4 Bluetooth, 5 CD, 6 FM, 7 AM, 8 DAB */
    int media_available;             /* track texts known */
    int playing;
    char title[96], artist[96], album[96];
    int position_s, duration_s;

    int gps_state;                   /* 0..2, 2 = fix */
    int pos_valid;                   /* position from the stock navigation (AppCom 11012) */
    double pos_lat, pos_lon;         /* degrees */
    unsigned pos_ms;                 /* now_ms of the last position */
    int pos_motion;                  /* 1 = the receiver also gave speed and course (RMC, measured by Doppler) */
    float pos_kmh, pos_course;       /* course 0..360, -1 = not given */
    double dest_lat, dest_lon;       /* destination picked on the Live screen, for CMD_NAVIT_DEST */
    char dest_name[64];
    car_t car;
    pop_t pop;

    int diagnostics;                 /* recording AppCom / Bluetooth events to a file */
    char version[32];
    unsigned now_ms;                 /* platform tick, for call timers */
    int date_day, date_month;        /* 0 = unknown */
    int weekday;                     /* 0 Sunday .. 6 Saturday */
    unsigned touch_ms;               /* last touch (map_now_ms) */
} ui_state_t;

extern ui_state_t ui;

enum { SCREEN_DASH, SCREEN_HOME, SCREEN_MEDIA, SCREEN_LIBRARY, SCREEN_ALBUM, SCREEN_PHONE, SCREEN_CONTACT,
       SCREEN_CAR, SCREEN_DEVICES, SCREEN_PAIR, SCREEN_SETUP, SCREEN_RADIO, SCREEN_LIVE, SCREEN_NAVI, SCREEN_ESP, SCREEN_KARAOKE };

void ui_init(void);
void ui_draw(void);
int  ui_draw_map(int *x, int *y, int *w, int *h);   /* after ui_frame() == 2: only the map; 0 = call ui_draw() instead */
int  ui_draw_progress(int *x, int *y, int *w, int *h);         /* the same for the player's page: only the bar and the time */
void ui_draw_times(unsigned *content, unsigned *dock, unsigned *overlays);   /* ms of the last ui_draw */                  /* redraws the whole screen into gfx_fb */
int  ui_touch_down(int x, int y);    /* returns 1 if the screen must be redrawn */
int  ui_touch_move(int x, int y);    /* finger moved while down: scrolls lists */
int  ui_touch_up(int x, int y);
int  ui_kmh(void);
int  ui_course(void);
int  ui_wants_frames(void);          /* 1 = call ui_frame() about every 100 ms (navigation glides) */
int  ui_frame(void);                 /* 0 = nothing, 2 = only the map moved, odd = redraw the screen */
int  ui_tick(void);
int  ui_music_bt(void);                /* the music screen is on Bluetooth */
void ui_set_music_bt(int on);                  /* about twice a second; returns 1 if the screen changed */
int  ui_screen(void);
int  ui_web_first(void);              /* the web radio is what "play" means at the moment */
void plat_car_source(int source);    /* platform: our music off, the car radio on (CR_FM, CR_AM, CR_DAB) */
void ui_toast(const char *text);     /* short message at the bottom, cleared by the next tap */
void ui_wheel(int key);              /* a steering-wheel key (drive.h DR_KEY_*) */
void ui_siri_state(int on);          /* the phone reports its voice recognition on / off */

/* platform: small text files next to the program (ziele.txt, fahrten.txt); load returns the length, -1 none */
int  plat_load_text(const char *name, char *buf, int size);
int  plat_save_text(const char *name, const char *text);   /* 1 = written */
void plat_voice_assist(int on);      /* the phone's voice assistant (Siri) on / off over hands-free */

int phone_connected(void);
int phone_in_call(void);

/* requests the UI sends to the platform layer */
enum {
    CMD_EXIT = 1,                    /* close this app: the stock SEAT menu is underneath */
    CMD_SHOW_NAVIGATION,             /* bring a stock program to the front; returns 0 if it is not running */
    CMD_SHOW_PHONE,
    CMD_SHOW_MEDIAPLAYER,
    CMD_SHOW_SEAT_MENU,
    CMD_DIAGNOSTICS_ON,
    CMD_DIAGNOSTICS_OFF,
    CMD_SAVE_SETTINGS,               /* store the settings below */
    CMD_ESP_MODE,                    /* settings.esp_port changed between "" and "bt": apply now */
    CMD_ESP_RECONNECT,               /* ESP32: end the connection and build it up again at once */
    CMD_START_NAVIT,                 /* bring Navit (OpenStreetMap) to the front, start it if needed */
    CMD_HAVE_NAVIT,                  /* 1 = Navit is installed */
    CMD_NAVIT_DEST,                  /* ui.dest_*: store it for Navit (bookmark) and open Navit */
};

/* settings (stored by the platform layer in settings.txt in the app folder) */
typedef struct {
    int auto_reconnect;              /* own reconnect manager (default on) */
    int name_swap;                   /* contact names "last first" */
    int resume_music;                /* continue the last track (paused) at start */
    int use_navit;                   /* Navi button: 1 Navit (OpenStreetMap), 0 the stock navigation */
    char esp_port[16];               /* ESP32 live-data modem: "" off, "COM7:", or "file" (emulator) */
    char esp_addr[18];               /* Bluetooth address of the paired ESP32 ("" not known yet) */
    int voice_on;                    /* spoken prompts (voice folder) */
    int cam_warn;                    /* speed-camera warning: off by default (driver use forbidden, StVO 23 1c) */
    int radio_last;                  /* the radio was used after the music: it has the second place in the dock */
    int radio_tab, radio_channel;    /* 0 car radio, 1 Enrico Ostendorf; its station */
    int eta[3];                      /* learned driving times per kind of road, 1000 = as assumed (map.h) */
    int mic_level;                   /* hands-free microphone: 0 as the phone app sets it, 1 quieter, 2 louder, 3 much louder */
    int mic_ns;                      /* noise filter: 0 as the phone app sets it (level 1), 1 strong (2), 2 strongest (3), 3 off */
    int eco_off;                     /* 1 = no fuel-saving tips over the map (the score is kept anyway) */
    int speed_warn_off, ask_off, break_off, ice_off;   /* 1 = that hint is switched off (all on by default); ask_off: unused, kept for settings.txt */
    int avoid_motorway, eco_route;   /* route options (map.h ROUTE_*) */
    int night_off;                   /* 1 = the map is not dimmed after sunset */
    int theme;                       /* 0 light by day / dark at night, 1 always light, 2 always dark */
    int fuel_kind, price[3];         /* trip cost: 0 E10, 1 E5, 2 diesel; euro x 1000 per litre, 0 = not known */
    int lyric_ms;                    /* karaoke: the text this much earlier (+) or later (-) */
} settings_t;
extern settings_t settings;
int platform_command(int cmd);       /* 1 = done */

#endif
