/* drive - helpers while driving. Platform independent, tested in test/drive_test.c.
 *
 *   - places: favourites (typed into ziele.txt) and the last destinations, with the hours they were
 *     driven to, so the right one can be offered by the time of day
 *   - trip log (fahrten.txt): distance, minutes, consumption and cost per drive, from the car's trip computer
 *   - hints: ice, cold engine, a break after two hours, over the speed limit, will the fuel last
 *   - steering-wheel keys: the press counters of MessageMflTasten (docs/car/can-signals.md 3.10)
 *   - fuel-saving trainer, like the original ECOTRAINER (docs/system/user-shell.md 7.5): a score per drive and
 *     short tips while driving
 */
#ifndef DRIVE_H
#define DRIVE_H

#include "ui.h"

/* ---- places (ziele.txt). A line is "Name|address" (a favourite typed by hand), or as written back:
 * "F|name|address|lat|lon|n0,n1,n2,n3" (favourite) / "R|name||lat|lon|n0,n1,n2,n3" (recent destination).
 * n0..n3: how often it was driven to in the morning (5-10), midday (10-15), afternoon (15-20), night.
 * Any further field is ignored. */
#define DR_PLACES 16
typedef struct {
    char name[40], query[96];
    double lat, lon;
    int have_pos, fav;
    unsigned short used[4];
} dr_place_t;
extern dr_place_t dr_places[DR_PLACES];
extern int dr_place_count;
extern int dr_places_dirty;                    /* changed: write ziele.txt again */

int  dr_places_parse(const char *text);       /* replaces the list; returns the count */
int  dr_places_format(char *out, int size);   /* returns the length, -1 = too small */
int  dr_bucket(int hour);                     /* 0..3 */
/* a destination was picked: counts it for this hour, puts a new one at the top of the recent ones */
int  dr_place_used(const char *name, double lat, double lon, int hour);
void dr_place_set_pos(int index, double lat, double lon);
/* the place to offer at this hour: used there at least twice and more often than any other; -1 = none */
int  dr_suggest(int hour);
/* favourites first, then recent ones, newest first; returns how many indexes were written */
int  dr_places_order(int *idx, int max);

/* ---- trip log (fahrten.txt): "T|month|day|hour|minute|km|minutes|l/100km x10|cents[|eco score]" */
#define DR_TRIPS 30
typedef struct { int month, day, hour, minute, km, minutes, cons_tenths, cents, eco; } dr_trip_t;   /* eco -1: none */
extern dr_trip_t dr_trips[DR_TRIPS];          /* newest first */
extern int dr_trip_count;
int  dr_trips_parse(const char *text);
int  dr_trips_format(char *out, int size);
/* call with every car update; price: euro x 1000 per litre, 0 = unknown. Returns 1 when a drive ended and was
 * added at the top of dr_trips. */
int  dr_trip_tick(const car_t *c, int month, int day, int hour, int minute, int price_milli);

/* ---- hints, call about twice a second */
enum { DR_EV_ICE = 1, DR_EV_BREAK = 2, DR_EV_SPEEDING = 4, DR_EV_WARM = 8 };
typedef struct {
    int cold;                                  /* engine not warm yet (oil or coolant under 60 C) */
    int speeding;                              /* over the limit now (after 3 s, with a tolerance) */
    int drive_min;                             /* minutes driven without a break of 15 min */
    int ice_shown;
} dr_hint_t;
extern dr_hint_t dr_hint;
int  dr_hints_tick(unsigned now_ms, const car_t *c, int kmh, int limit);   /* returns DR_EV_* that just happened */

/* will the fuel last? range_km from the car, km to go: 0 yes, 1 tight (less than 50 km left on arrival),
 * 2 no, -1 unknown. rest = km left on arrival. */
int  dr_fuel_check(int range_km, int left_km, int *rest);

/* ---- fuel-saving trainer. Call about twice a second with the car values (car speed, gear, acceleration,
 * consumption). Scores the drive like the original: shifting (gear the car recommends, or under 2500 rpm when the
 * car sends no recommendation), anticipation (acceleration and braking within +-1.5 m/s^2) and coasting (overrun
 * fuel cut-off: consumption 0). Without the car's acceleration it is taken from the speed. */
enum { DR_ECO_NONE, DR_ECO_UPSHIFT, DR_ECO_RPM, DR_ECO_GENTLE, DR_ECO_ANTICIPATE, DR_ECO_COAST, DR_ECO_IDLE,
       DR_ECO_FAST, DR_ECO_KINDS };
typedef struct {
    int score;                                 /* this drive 0..100; -1 = under a minute of driving */
    int shift_pct, smooth_pct, coast_pct;      /* good share in % of the driving time; shift -1 = no data */
    int live;                                  /* about the last half minute, 0..100; -1 = not driven yet */
    int hint, hint_gear;                       /* the tip to show now (DR_ECO_*), gear for DR_ECO_UPSHIFT */
    unsigned moving_ms;
} dr_eco_t;
extern dr_eco_t dr_eco;
int  dr_eco_tick(unsigned now_ms, const car_t *c);   /* returns a tip that just began (DR_ECO_*), or 0 */

/* ---- steering-wheel keys. d = MessageMflTasten data: d[0] last code, d[1..4] press counters (right arrow,
 * left arrow, code 0x32, phone key), 0xFF = long press. Returns DR_KEY_* for a new press, or 0. The counters are
 * cleared by whoever reads them; *clear is set to 1 when the caller should clear them. */
enum { DR_KEY_NEXT = 1, DR_KEY_PREV, DR_KEY_VOICE, DR_KEY_PHONE };
int  dr_wheel(const unsigned char d[7], int *clear);
extern int dr_wheel_last_code;                /* the last code that changed, for the log */

#endif
