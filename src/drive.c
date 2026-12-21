/* drive - see drive.h */
#include "drive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

dr_place_t dr_places[DR_PLACES];
int dr_place_count, dr_places_dirty;
dr_trip_t dr_trips[DR_TRIPS];
int dr_trip_count;
dr_hint_t dr_hint;
int dr_wheel_last_code;
dr_eco_t dr_eco = { -1, -1, 100, 0, -1, 0, 0, 0 };

static void copy(char *dst, size_t size, const char *src, size_t n)
{
    if (n >= size) n = size - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* splits one line at '|' into at most max fields (in place); returns the count */
static int split(char *line, char **f, int max)
{
    int n = 0;
    f[n++] = line;
    while (*line && n < max) {
        if (*line == '|') { *line = 0; f[n++] = line + 1; }
        line++;
    }
    return n;
}

static void trim(char *s)
{
    size_t n = strlen(s);
    char *p = s;
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

/* ---------------------------------------------------------------- places */

int dr_bucket(int hour)
{
    if (hour >= 5 && hour < 10) return 0;
    if (hour >= 10 && hour < 15) return 1;
    if (hour >= 15 && hour < 20) return 2;
    return 3;
}

int dr_places_parse(const char *text)
{
    const char *p = text;
    dr_place_count = 0;
    while (p && *p && dr_place_count < DR_PLACES) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char line[256], *f[7];
        int k;
        copy(line, sizeof line, p, n);
        p = e ? e + 1 : NULL;
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        k = split(line, f, 7);
        {
            dr_place_t *d = &dr_places[dr_place_count];
            memset(d, 0, sizeof *d);
            if ((!strcmp(f[0], "F") || !strcmp(f[0], "R")) && k >= 3) {
                d->fav = f[0][0] == 'F';
                trim(f[1]); trim(f[2]);
                copy(d->name, sizeof d->name, f[1], strlen(f[1]));
                copy(d->query, sizeof d->query, f[2], strlen(f[2]));
                if (k >= 5 && f[3][0] && f[4][0]) {
                    d->lat = atof(f[3]); d->lon = atof(f[4]);
                    d->have_pos = d->lat != 0 || d->lon != 0;
                }
                if (k >= 6) {
                    unsigned a = 0, b = 0, c = 0, x = 0;
                    sscanf(f[5], "%u,%u,%u,%u", &a, &b, &c, &x);
                    d->used[0] = (unsigned short)a; d->used[1] = (unsigned short)b;
                    d->used[2] = (unsigned short)c; d->used[3] = (unsigned short)x;
                }
            } else if (k >= 2) {                         /* "Name|address", typed by hand */
                d->fav = 1;
                trim(f[0]); trim(f[1]);
                copy(d->name, sizeof d->name, f[0], strlen(f[0]));
                copy(d->query, sizeof d->query, f[1], strlen(f[1]));
            } else continue;
            if (!d->name[0] || (!d->query[0] && !d->have_pos)) continue;
            dr_place_count++;
        }
    }
    dr_places_dirty = 0;
    return dr_place_count;
}

int dr_places_format(char *out, int size)
{
    int k, n = 0;
    for (k = 0; k < dr_place_count; k++) {
        const dr_place_t *d = &dr_places[k];
        char pos[48] = "|";
        int w;
        if (d->have_pos) sprintf(pos, "%.6f|%.6f", d->lat, d->lon);
        w = snprintf(out + n, size - n, "%s|%s|%s|%s|%u,%u,%u,%u\r\n", d->fav ? "F" : "R", d->name, d->query, pos,
                     d->used[0], d->used[1], d->used[2], d->used[3]);
        if (w < 0 || w >= size - n) return -1;
        n += w;
    }
    if (size > 0) out[n] = 0;
    return n;
}

static int same_place(const dr_place_t *d, const char *name, double lat, double lon)
{
    double dl = d->lat - lat, dn = d->lon - lon;
    if (d->have_pos && dl * dl + dn * dn < 0.0004 * 0.0004) return 1;     /* within about 40 m */
    return !d->have_pos && !strcmp(d->name, name);
}

int dr_place_used(const char *name, double lat, double lon, int hour)
{
    int k, b = dr_bucket(hour);
    dr_places_dirty = 1;
    for (k = 0; k < dr_place_count; k++)
        if (same_place(&dr_places[k], name, lat, lon) || (dr_places[k].fav && !strcmp(dr_places[k].name, name))) {
            dr_place_t *d = &dr_places[k];
            if (!d->have_pos) { d->lat = lat; d->lon = lon; d->have_pos = 1; }
            if (d->used[b] < 60000) d->used[b]++;
            if (!d->fav && k > 0) {                       /* a recent one moves to the front of the recent ones */
                dr_place_t t = *d;
                int first = 0;
                while (first < dr_place_count && dr_places[first].fav) first++;
                if (k > first) { memmove(&dr_places[first + 1], &dr_places[first], (k - first) * sizeof t); dr_places[first] = t; return first; }
            }
            return k;
        }
    {   /* new: a recent one, after the favourites; the oldest recent one goes when full */
        dr_place_t t;
        int first = 0;
        memset(&t, 0, sizeof t);
        copy(t.name, sizeof t.name, name, strlen(name));
        t.lat = lat; t.lon = lon; t.have_pos = 1;
        t.used[b] = 1;
        while (first < dr_place_count && dr_places[first].fav) first++;
        if (first >= DR_PLACES) return -1;                       /* only favourites: none kept */
        if (dr_place_count < DR_PLACES) dr_place_count++;
        memmove(&dr_places[first + 1], &dr_places[first], (dr_place_count - 1 - first) * sizeof t);
        dr_places[first] = t;
        return first;
    }
}

void dr_place_set_pos(int index, double lat, double lon)
{
    if (index < 0 || index >= dr_place_count) return;
    dr_places[index].lat = lat; dr_places[index].lon = lon; dr_places[index].have_pos = 1;
    dr_places_dirty = 1;
}

int dr_suggest(int hour)
{
    int k, b = dr_bucket(hour), best = -1, best_n = 1, second = 0;
    for (k = 0; k < dr_place_count; k++) {
        int n = dr_places[k].used[b];
        if (n > best_n) { second = best_n; best_n = n; best = k; }
        else if (n == best_n) second = n;
    }
    return best >= 0 && best_n > second ? best : -1;
}

int dr_places_order(int *idx, int max)
{
    int k, n = 0;
    for (k = 0; k < dr_place_count && n < max; k++) if (dr_places[k].fav) idx[n++] = k;
    for (k = 0; k < dr_place_count && n < max; k++) if (!dr_places[k].fav) idx[n++] = k;
    return n;
}

/* ---------------------------------------------------------------- trip log */

int dr_trips_parse(const char *text)
{
    const char *p = text;
    dr_trip_count = 0;
    while (p && *p && dr_trip_count < DR_TRIPS) {
        dr_trip_t t;
        t.eco = -1;
        if (sscanf(p, "T|%d|%d|%d|%d|%d|%d|%d|%d|%d", &t.month, &t.day, &t.hour, &t.minute, &t.km, &t.minutes,
                   &t.cons_tenths, &t.cents, &t.eco) >= 8) {
            if (t.eco < 0 || t.eco > 100) t.eco = -1;
            dr_trips[dr_trip_count++] = t;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    return dr_trip_count;
}

int dr_trips_format(char *out, int size)
{
    int k, n = 0;
    for (k = 0; k < dr_trip_count; k++) {
        const dr_trip_t *t = &dr_trips[k];
        int w = t->eco >= 0
            ? snprintf(out + n, size - n, "T|%d|%d|%d|%d|%d|%d|%d|%d|%d\r\n", t->month, t->day, t->hour, t->minute,
                       t->km, t->minutes, t->cons_tenths, t->cents, t->eco)
            : snprintf(out + n, size - n, "T|%d|%d|%d|%d|%d|%d|%d|%d\r\n", t->month, t->day, t->hour, t->minute,
                       t->km, t->minutes, t->cons_tenths, t->cents);
        if (w < 0 || w >= size - n) return -1;
        n += w;
    }
    if (size > 0) out[n] = 0;
    return n;
}

/* the car's "since start" values (MFA 0x62B): when the ignition comes on and the last ones while it is on */
static struct { int on, have_start, km0, min0, cl0, km, min, cl, month, day, hour, minute; } trip;

int dr_trip_tick(const car_t *c, int month, int day, int hour, int minute, int price_milli)
{
    int on = c->ignition_valid && c->ignition;
    if (!c->docked || !c->ignition_valid) return 0;
    if (on && !trip.on) {                                /* ignition on: a drive may begin */
        trip.on = 1;
        trip.have_start = 0;
        trip.month = month; trip.day = day; trip.hour = hour; trip.minute = minute;
    }
    if (on && c->trip_valid) {
        int cl = c->trip_km * c->consumption_avg_tenths / 10;   /* centilitres: km x l/100km */
        if (!trip.have_start) { trip.have_start = 1; trip.km0 = c->trip_km; trip.min0 = c->trip_min; trip.cl0 = cl; }
        trip.km = c->trip_km; trip.min = c->trip_min; trip.cl = cl;
    }
    if (!on && trip.on) {                                /* ignition off: the drive ends */
        dr_trip_t t;
        int km, mins, cl;
        trip.on = 0;
        if (!trip.have_start) return 0;
        if (trip.km >= trip.km0 && trip.min >= trip.min0 && trip.km0 > 0) {   /* the car kept counting from before */
            km = trip.km - trip.km0; mins = trip.min - trip.min0; cl = trip.cl - trip.cl0;
        } else { km = trip.km; mins = trip.min; cl = trip.cl; }               /* it began again at 0 */
        if (km < 1) return 0;
        if (cl < 0) cl = 0;
        t.month = trip.month; t.day = trip.day; t.hour = trip.hour; t.minute = trip.minute;
        t.km = km; t.minutes = mins;
        t.cons_tenths = cl * 10 / km;
        t.cents = price_milli > 0 ? (int)((long)cl * price_milli / 1000) : 0;
        t.eco = dr_eco.score;
        if (dr_trip_count < DR_TRIPS) dr_trip_count++;
        memmove(&dr_trips[1], &dr_trips[0], (dr_trip_count - 1) * sizeof t);
        dr_trips[0] = t;
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- hints */

static struct { unsigned last_ms, over_ms, under_ms, stand_ms, drive_ms, break_at_ms; int on, warm_said; } hs;

int dr_hints_tick(unsigned now_ms, const car_t *c, int kmh, int limit)
{
    int ev = 0, on = c->docked && (!c->ignition_valid || c->ignition);
    unsigned dt = hs.last_ms ? now_ms - hs.last_ms : 0;
    if (dt > 5000) dt = 0;                                   /* a gap (standby): not counted */
    hs.last_ms = now_ms;

    if (!on) {                                               /* ignition off: next time all again */
        if (hs.on) { dr_hint.ice_shown = 0; hs.warm_said = 0; }
        hs.on = 0;
        hs.stand_ms += dt;
        dr_hint.cold = 0; dr_hint.speeding = 0;
    } else {
        hs.on = 1;
        /* ice: once per drive at 3 C or less; again only after it was above 5 C */
        if (c->outside_valid) {
            if (c->outside_tenths <= 30 && !dr_hint.ice_shown) { dr_hint.ice_shown = 1; ev |= DR_EV_ICE; }
            else if (c->outside_tenths > 50) dr_hint.ice_shown = 0;
        }
        /* cold engine: oil if the car sends it, else coolant */
        {
            int was = dr_hint.cold, t = c->oil_valid ? c->oil_c : c->coolant_valid ? c->coolant_c : 999;
            dr_hint.cold = t < 60 && (!c->rpm_valid || c->rpm > 300);
            if (was && !dr_hint.cold && !hs.warm_said && t != 999) { hs.warm_said = 1; ev |= DR_EV_WARM; }
        }
        /* a break: 2 h driving; standing 15 min counts as one */
        if (kmh >= 10) { hs.drive_ms += dt; hs.stand_ms = 0; }
        else if (kmh < 3) hs.stand_ms += dt;
    }
    if (hs.stand_ms >= 15 * 60000u) { hs.drive_ms = 0; hs.break_at_ms = 0; }
    dr_hint.drive_min = (int)(hs.drive_ms / 60000);
    if (hs.drive_ms >= 120 * 60000u && hs.drive_ms >= hs.break_at_ms + (hs.break_at_ms ? 30 * 60000u : 0) && kmh >= 10) {
        hs.break_at_ms = hs.drive_ms;                        /* again after 30 more minutes */
        ev |= DR_EV_BREAK;
    }
    /* over the limit: tolerance 4 km/h up to 50, else 7 %; 3 s over to start, 5 s at the limit to end */
    if (on && limit > 0 && limit < 200) {
        int tol = limit <= 50 ? 4 : limit * 7 / 100;
        if (kmh > limit + tol) {
            hs.under_ms = 0;
            hs.over_ms += dt;
            if (!dr_hint.speeding && hs.over_ms >= 3000) { dr_hint.speeding = 1; ev |= DR_EV_SPEEDING; }
        } else {
            hs.over_ms = 0;
            if (kmh <= limit + 1) hs.under_ms += dt;
            if (dr_hint.speeding && hs.under_ms >= 5000) dr_hint.speeding = 0;
        }
    } else { hs.over_ms = hs.under_ms = 0; dr_hint.speeding = 0; }
    return ev;
}

/* ---------------------------------------------------------------- fuel-saving trainer */

#define ECO_ACCEL      150      /* cm/s^2: harder than this counts as not anticipating (original AGrenz +-1.5) */
#define ECO_BRAKE_TIP  250      /* braking this hard gives the "earlier off the gas" tip */
#define ECO_RPM        2500
#define ECO_SHOW_MS    5000     /* a tip stays this long */

static const unsigned eco_pause_ms[DR_ECO_KINDS] = { 0, 20000, 30000, 30000, 45000, 180000, 0, 600000 };

static struct {
    unsigned last_ms, hint_until, last_hint_ms, next_ok[DR_ECO_KINDS];
    unsigned mov, shift_n, shift_bad, smooth_bad, coast;              /* ms of this drive */
    unsigned wrong_ms, rpm_ms, acc_ms, brake_ms, coast_ms, stand_ms, fast_ms;
    unsigned sp_ms;                                                   /* speed sample for the derived acceleration */
    int on, sp_tenths, sp_have, accel, brake_tip, idle_said, live_x100;
} es;

static int eco_tip(unsigned now, int kind, int gear)
{
    if (now < es.next_ok[kind] || (es.last_hint_ms && now - es.last_hint_ms < 10000 && dr_eco.hint != kind)) return 0;
    es.next_ok[kind] = now + eco_pause_ms[kind];
    es.last_hint_ms = now;
    es.hint_until = now + ECO_SHOW_MS;
    dr_eco.hint = kind;
    dr_eco.hint_gear = gear;
    return kind;
}

int dr_eco_tick(unsigned now, const car_t *c)
{
    int tip = 0, on = c->docked && c->speed_valid && (!c->ignition_valid || c->ignition);
    int kmh = c->speed_valid ? c->speed_tenths / 10 : 0, moving, a, coasting, wrong = 0, shift_known = 0;
    unsigned dt = es.last_ms ? now - es.last_ms : 0;
    if (dt > 5000) dt = 0;
    es.last_ms = now;
    if (dr_eco.hint && now >= es.hint_until) dr_eco.hint = 0;

    if (on && !es.on) {                                       /* a new drive: all from zero */
        unsigned k;
        memset(&es, 0, sizeof es);
        es.last_ms = now;
        for (k = 0; k < DR_ECO_KINDS; k++) es.next_ok[k] = now + 60000;   /* no tips in the first minute */
        es.next_ok[DR_ECO_UPSHIFT] = es.next_ok[DR_ECO_RPM] = now + 20000;
        dr_eco.score = -1; dr_eco.shift_pct = -1; dr_eco.smooth_pct = 100; dr_eco.coast_pct = 0;
        dr_eco.live = -1; dr_eco.hint = 0; dr_eco.moving_ms = 0;
        es.on = 1;
        es.live_x100 = 8000;
    }
    if (!on) { es.on = 0; dr_eco.hint = 0; return 0; }

    /* acceleration: the car's, else from the speed over at least a second */
    if (c->accel_valid) es.accel = (es.accel * 6 + c->accel_cms2 * 4) / 10;
    else if (!es.sp_have) { es.sp_have = 1; es.sp_tenths = c->speed_tenths; es.sp_ms = now; }
    else if (now - es.sp_ms >= 1000) {
        es.accel = (int)((long)(c->speed_tenths - es.sp_tenths) * 100000 / (36L * (long)(now - es.sp_ms)));
        es.sp_tenths = c->speed_tenths; es.sp_ms = now;
    }
    a = es.accel;
    moving = kmh >= 6;
    coasting = moving && kmh >= 20 && c->now_valid && c->cons_unit == 1 && c->consumption_now_tenths == 0;

    /* shifting: the gear the car recommends, else engine speed */
    if (c->gear_valid && c->gear > 0) {
        shift_known = 1;
        wrong = c->gear_rec > c->gear;
    } else if (c->rpm_valid && c->rpm > 0) {
        shift_known = 1;
        wrong = kmh >= 15 && c->rpm > ECO_RPM && a >= 0;
    }
    if (moving && wrong) es.wrong_ms += dt; else es.wrong_ms = 0;

    if (moving) {
        int good = 1;
        es.mov += dt;
        if (shift_known) {
            es.shift_n += dt;
            if (es.wrong_ms >= 2000) { es.shift_bad += dt; good = 0; }
        }
        if (a > ECO_ACCEL) es.acc_ms += dt; else es.acc_ms = 0;
        if (a < -ECO_ACCEL) es.brake_ms += dt; else es.brake_ms = 0;
        if (es.acc_ms >= 1200 || es.brake_ms >= 1200) { es.smooth_bad += dt; good = 0; }
        if (coasting) { es.coast += dt; es.coast_ms += dt; good = 1; } else es.coast_ms = 0;
        /* the live value: about the last half minute */
        es.live_x100 += (int)((long)((good ? 10000 : 0) - es.live_x100) * (long)(dt > 30000 ? 30000 : dt) / 30000);
        dr_eco.live = es.live_x100 / 100;
        es.stand_ms = 0; es.idle_said = 0;
        if (kmh >= 130) es.fast_ms += dt; else es.fast_ms = 0;
    } else {
        es.wrong_ms = es.acc_ms = es.coast_ms = es.fast_ms = 0;
        if (kmh < 1 && c->rpm_valid && c->rpm > 400) es.stand_ms += dt; else es.stand_ms = 0;
    }

    dr_eco.moving_ms = es.mov;
    dr_eco.shift_pct = es.shift_n >= 10000 ? 100 - (int)((unsigned long long)es.shift_bad * 100 / es.shift_n) : -1;
    dr_eco.smooth_pct = es.mov ? 100 - (int)((unsigned long long)es.smooth_bad * 100 / es.mov) : 100;
    dr_eco.coast_pct = es.mov ? (int)((unsigned long long)es.coast * 100 / es.mov) : 0;
    if (es.mov >= 60000) {
        int bonus = (dr_eco.coast_pct > 20 ? 20 : dr_eco.coast_pct) / 2;
        dr_eco.score = dr_eco.shift_pct >= 0 ? (dr_eco.shift_pct * 45 + dr_eco.smooth_pct * 45) / 100 + bonus
                                             : dr_eco.smooth_pct * 90 / 100 + bonus;
        if (dr_eco.score > 100) dr_eco.score = 100;
    }

    /* tips: the most useful first, one at a time */
    if (es.brake_ms >= 800 && a < -ECO_BRAKE_TIP) es.brake_tip = 1;
    if (es.wrong_ms >= 2000) {
        if (c->gear_valid && c->gear_rec > c->gear) tip = eco_tip(now, DR_ECO_UPSHIFT, c->gear_rec);
        else tip = eco_tip(now, DR_ECO_RPM, 0);
    }
    if (!tip && es.acc_ms >= 1200 && kmh < 100) tip = eco_tip(now, DR_ECO_GENTLE, 0);
    if (!tip && es.brake_tip && a > -50) { es.brake_tip = 0; tip = eco_tip(now, DR_ECO_ANTICIPATE, 0); }  /* after braking */
    if (!tip && es.coast_ms >= 3000) tip = eco_tip(now, DR_ECO_COAST, 0);
    if (!tip && es.fast_ms >= 20000) tip = eco_tip(now, DR_ECO_FAST, 0);
    if (!tip && es.stand_ms >= 90000 && !es.idle_said) { es.idle_said = 1; tip = eco_tip(now, DR_ECO_IDLE, 0); }
    if (dr_eco.hint == DR_ECO_UPSHIFT && !(c->gear_valid && c->gear_rec > c->gear)) dr_eco.hint = 0;   /* done */
    return tip;
}

int dr_fuel_check(int range_km, int left_km, int *rest)
{
    int r;
    if (range_km <= 0 || left_km < 0) return -1;
    r = range_km - left_km;
    if (rest) *rest = r;
    return r < 0 ? 2 : r < 50 ? 1 : 0;
}

/* ---------------------------------------------------------------- steering wheel */

static unsigned char wheel_prev[7];
static int wheel_have;

int dr_wheel(const unsigned char d[7], int *clear)
{
    static const int key_of[5] = { 0, DR_KEY_NEXT, DR_KEY_PREV, DR_KEY_VOICE, DR_KEY_PHONE };
    int k, ev = 0;
    *clear = 0;
    if (d[0] != wheel_prev[0] && d[0]) dr_wheel_last_code = d[0];
    if (!wheel_have) {                                   /* the first look: what is there is old */
        wheel_have = 1;
        memcpy(wheel_prev, d, 7);
        for (k = 1; k <= 4; k++) if (d[k] && d[k] != 0xFF) *clear = 1;
        return 0;
    }
    for (k = 1; k <= 4 && !ev; k++) {
        int now = d[k], was = wheel_prev[k];
        if (now == 0 || now == was) continue;
        *clear = 1;
        if (now == 0xFF) {                               /* long press: only the voice and phone keys use it */
            if (k >= 3) ev = key_of[k];
            continue;
        }
        if (now > was || was == 0xFF) ev = key_of[k];    /* counted up (or cleared by someone and counted again) */
    }
    memcpy(wheel_prev, d, 7);
    if (*clear) for (k = 1; k <= 4; k++) wheel_prev[k] = 0;   /* the caller clears them now */
    return ev;
}
