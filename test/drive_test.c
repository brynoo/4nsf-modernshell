/* drive.c tests: places file, suggestion by hour, trip log, hints, fuel check, steering-wheel counters */
#include "drive.h"

#include <stdio.h>
#include <string.h>

ui_state_t ui;
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static car_t on_car(void)
{
    car_t c;
    memset(&c, 0, sizeof c);
    c.docked = 1; c.ignition_valid = 1; c.ignition = 1;
    return c;
}

int main(void)
{
    char buf[4096];
    int k, clear;

    /* ---- places: the owner's short form, then written back and read again */
    CHECK(dr_places_parse("# Ziele\r\nOma | Hauptstr. 1 12345 Musterdorf\r\n\r\nArbeit|Bahnhofstr 3 Musterstadt\n") == 2);
    CHECK(!strcmp(dr_places[0].name, "Oma") && !strcmp(dr_places[0].query, "Hauptstr. 1 12345 Musterdorf"));
    CHECK(dr_places[0].fav && !dr_places[0].have_pos);
    k = dr_place_used("Oma", 53.1, 9.0, 7);             /* favourite found by its name, gets the position */
    CHECK(k == 0 && dr_places[0].have_pos && dr_places[0].used[0] == 1);
    k = dr_place_used("Baumarkt", 53.3, 8.8, 16);       /* new: a recent one after the favourites */
    CHECK(k == 2 && !dr_places[2].fav && dr_places[2].used[2] == 1);
    k = dr_place_used("Kino", 53.31, 8.81, 21);
    CHECK(k == 2 && !strcmp(dr_places[3].name, "Baumarkt"));
    k = dr_place_used("Baumarkt (2)", 53.3, 8.8, 17);   /* same spot: counted, moves to the front again */
    CHECK(k == 2 && !strcmp(dr_places[2].name, "Baumarkt") && dr_places[2].used[2] == 2);
    CHECK(dr_suggest(16) == 2);                          /* afternoon: twice the Baumarkt */
    CHECK(dr_suggest(8) == -1);                          /* morning: only once Oma, not enough */
    dr_place_used("Oma", 53.1, 9.0, 6);
    CHECK(dr_suggest(9) == 0);
    CHECK(dr_places_format(buf, sizeof buf) > 0);
    CHECK(strstr(buf, "F|Oma|Hauptstr. 1 12345 Musterdorf|53.100000|9.000000|2,0,0,0") != NULL);
    CHECK(dr_places_parse(buf) == 4 && dr_places[2].used[2] == 2 && dr_places[0].used[0] == 2 && dr_places[3].have_pos);
    {
        int idx[DR_PLACES], n = dr_places_order(idx, DR_PLACES);
        CHECK(n == 4 && idx[0] == 0 && idx[1] == 1 && idx[2] == 2);
    }
    for (k = 0; k < 30; k++) dr_place_used("x", 40 + k, 10, 12);       /* full: the oldest recent ones go */
    CHECK(dr_place_count == DR_PLACES && dr_places[0].fav && dr_places[1].fav && !strcmp(dr_places[2].name, "x"));
    CHECK(dr_places_format(buf, 10) == -1);

    /* ---- an old time window after the address is ignored, and not written back */
    CHECK(dr_places_parse("Zuhause|Am Platz 1 12345 Ort|8:20-8:50\nOma|Hauptstr. 1\n") == 2);
    CHECK(!strcmp(dr_places[0].query, "Am Platz 1 12345 Ort") && dr_places[0].fav && dr_places[1].fav);
    CHECK(dr_places_format(buf, sizeof buf) > 0 && strstr(buf, "F|Zuhause|Am Platz 1 12345 Ort|||0,0,0,0\r\n"));
    CHECK(dr_places_parse("F|Zuhause|Am Platz 1|53.1|8.8|1,0,0,0|8:20-8:50\n") == 1 && dr_places[0].used[0] == 1);

    /* ---- trip log: the car keeps counting from an earlier drive (no reset within 2 h) */
    {
        car_t c = on_car();
        c.trip_valid = 1; c.trip_km = 100; c.trip_min = 90; c.consumption_avg_tenths = 60;   /* 6,0 l */
        dr_trip_count = 0;
        CHECK(dr_trip_tick(&c, 12, 18, 7, 30, 1800) == 0);
        c.trip_km = 120; c.trip_min = 110; c.consumption_avg_tenths = 62;   /* 20 km: 7,44 - 6 = 1,44 l */
        CHECK(dr_trip_tick(&c, 12, 18, 7, 50, 1800) == 0);
        c.ignition = 0;
        CHECK(dr_trip_tick(&c, 12, 18, 7, 51, 1800) == 1);
        CHECK(dr_trip_count == 1 && dr_trips[0].km == 20 && dr_trips[0].minutes == 20 && dr_trips[0].hour == 7);
        CHECK(dr_trips[0].cons_tenths == 72 && dr_trips[0].cents == 259);
        /* a new drive after the car began again at 0 */
        c.ignition = 1; c.trip_km = 0; c.trip_min = 0; c.consumption_avg_tenths = 0;
        dr_trip_tick(&c, 12, 18, 18, 0, 0);
        c.trip_km = 8; c.trip_min = 12; c.consumption_avg_tenths = 80;
        dr_trip_tick(&c, 12, 18, 18, 12, 0);
        c.ignition = 0;
        CHECK(dr_trip_tick(&c, 12, 18, 18, 13, 0) == 1);
        CHECK(dr_trips[0].km == 8 && dr_trips[0].cons_tenths == 80 && dr_trips[0].cents == 0 && dr_trips[1].km == 20);
        /* too short: nothing */
        c.ignition = 1; c.trip_km = 8; dr_trip_tick(&c, 12, 18, 19, 0, 0);
        c.ignition = 0; CHECK(dr_trip_tick(&c, 12, 18, 19, 1, 0) == 0 && dr_trip_count == 2);
        CHECK(dr_trips_format(buf, sizeof buf) > 0 && dr_trips_parse(buf) == 2 && dr_trips[1].cents == 259);
    }

    /* ---- hints */
    {
        car_t c = on_car();
        unsigned t = 1000;
        int ev, i;
        c.outside_valid = 1; c.outside_tenths = 25;
        c.oil_valid = 1; c.oil_c = 40; c.rpm_valid = 1; c.rpm = 800;
        ev = dr_hints_tick(t, &c, 0, 0);
        CHECK((ev & DR_EV_ICE) && dr_hint.cold);
        CHECK(!(dr_hints_tick(t += 500, &c, 0, 0) & DR_EV_ICE));            /* once */
        c.oil_c = 65;
        CHECK(dr_hints_tick(t += 500, &c, 0, 0) & DR_EV_WARM);
        CHECK(!dr_hint.cold);
        /* speeding at 50: 54 is fine, 56 for 3 s is not */
        for (i = 0; i < 10; i++) ev = dr_hints_tick(t += 500, &c, 54, 50);
        CHECK(!dr_hint.speeding);
        for (i = 0, ev = 0; i < 7; i++) ev |= dr_hints_tick(t += 500, &c, 56, 50);
        CHECK(dr_hint.speeding && (ev & DR_EV_SPEEDING));
        for (i = 0; i < 4; i++) dr_hints_tick(t += 500, &c, 50, 50);
        CHECK(dr_hint.speeding);                                           /* not yet: 5 s */
        for (i = 0; i < 8; i++) dr_hints_tick(t += 500, &c, 50, 50);
        CHECK(!dr_hint.speeding);
        CHECK(!dr_hint.speeding && !(dr_hints_tick(t += 500, &c, 130, 255) & DR_EV_SPEEDING));   /* no limit */
        /* a break after 2 h, with 2 h of ticks */
        for (i = 0, ev = 0; i < 2 * 3600 * 2 + 10; i++) ev |= dr_hints_tick(t += 500, &c, 100, 0);
        CHECK(ev & DR_EV_BREAK);
        CHECK(dr_hint.drive_min >= 120);
        for (i = 0; i < 15 * 60 * 2 + 2; i++) dr_hints_tick(t += 500, &c, 0, 0);
        CHECK(dr_hint.drive_min == 0);
        /* ignition off and on: the ice hint again */
        c.ignition = 0; dr_hints_tick(t += 500, &c, 0, 0);
        c.ignition = 1; CHECK(dr_hints_tick(t += 500, &c, 0, 0) & DR_EV_ICE);
    }

    /* ---- fuel */
    {
        int rest = 0;
        CHECK(dr_fuel_check(300, 120, &rest) == 0 && rest == 180);
        CHECK(dr_fuel_check(150, 120, &rest) == 1 && rest == 30);
        CHECK(dr_fuel_check(100, 120, &rest) == 2 && rest == -20);
        CHECK(dr_fuel_check(0, 120, &rest) == -1);
    }

    /* ---- steering wheel */
    {
        unsigned char d[7] = { 0, 0, 0, 0, 0, 0x1A, 0 };
        CHECK(dr_wheel(d, &clear) == 0 && !clear);
        d[0] = 2; d[1] = 1;
        CHECK(dr_wheel(d, &clear) == DR_KEY_NEXT && clear && dr_wheel_last_code == 2);
        d[1] = 0;                                         /* the caller cleared it */
        CHECK(dr_wheel(d, &clear) == 0);
        d[0] = 3; d[2] = 1;
        CHECK(dr_wheel(d, &clear) == DR_KEY_PREV);
        d[2] = 0; dr_wheel(d, &clear);
        d[0] = 0x32; d[3] = 0xFF;                         /* long press of the 0x32 key */
        CHECK(dr_wheel(d, &clear) == DR_KEY_VOICE);
        d[3] = 0; dr_wheel(d, &clear);
        d[0] = 2; d[1] = 0xFF;                            /* long press on the wheel: nothing */
        CHECK(dr_wheel(d, &clear) == 0 && clear);
        d[1] = 0; dr_wheel(d, &clear);
        d[0] = 0x1A; d[4] = 2;
        CHECK(dr_wheel(d, &clear) == DR_KEY_PHONE);
        d[4] = 0; d[0] = 0x45;                            /* an unknown code is only noted */
        CHECK(dr_wheel(d, &clear) == 0 && dr_wheel_last_code == 0x45);
    }

    /* ---- fuel-saving trainer */
    {
        car_t c = on_car();
        unsigned t = 1000000;
        int k, tip, seen;
        c.speed_valid = 1; c.speed_tenths = 500; c.rpm_valid = 1; c.rpm = 1800;
        c.gear_valid = 1; c.gear = 4; c.gear_rec = 0;
        c.now_valid = 1; c.cons_unit = 1; c.consumption_now_tenths = 60;
        c.accel_valid = 1; c.accel_cms2 = 0;
        CHECK(dr_eco_tick(t, &c) == 0 && dr_eco.score == -1);
        for (k = 0; k < 140; k++) { t += 500; dr_eco_tick(t, &c); }            /* 70 s calm in the right gear */
        CHECK(dr_eco.score == 90 && dr_eco.shift_pct == 100 && dr_eco.smooth_pct == 100 && dr_eco.live >= 85);
        /* the car recommends 5th: after 2 s a tip "5. Gang" */
        c.gear_rec = 5; seen = 0;
        for (k = 0; k < 8; k++) { t += 500; tip = dr_eco_tick(t, &c); if (tip == DR_ECO_UPSHIFT) seen = 1; }
        CHECK(seen && dr_eco.hint == DR_ECO_UPSHIFT && dr_eco.hint_gear == 5 && dr_eco.shift_pct < 100);
        c.gear = 5; c.gear_rec = 0; t += 500;
        CHECK(dr_eco_tick(t, &c) == 0 && dr_eco.hint == 0);                    /* shifted: the tip goes */
        for (k = 0; k < 24; k++) { t += 500; dr_eco_tick(t, &c); }            /* 12 s: tips keep 10 s apart */
        /* hard acceleration for 2 s */
        c.accel_cms2 = 300; seen = 0;
        for (k = 0; k < 6; k++) { t += 500; if (dr_eco_tick(t, &c) == DR_ECO_GENTLE) seen = 1; }
        CHECK(seen && dr_eco.smooth_pct < 100);
        c.accel_cms2 = 0;
        for (k = 0; k < 30; k++) { t += 500; dr_eco_tick(t, &c); }            /* 15 s: smoothed value back down */
        /* hard braking: the tip comes after the braking */
        c.accel_cms2 = -400; seen = 0;
        for (k = 0; k < 4; k++) { t += 500; if (dr_eco_tick(t, &c)) seen = 1; }
        CHECK(!seen);
        c.accel_cms2 = 0;
        for (k = 0; k < 6; k++) { t += 500; if (dr_eco_tick(t, &c) == DR_ECO_ANTICIPATE) seen = 1; }
        CHECK(seen);
        /* coasting (consumption 0) counts and earns a bonus */
        c.consumption_now_tenths = 0; seen = 0;
        for (k = 0; k < 40; k++) { t += 500; if (dr_eco_tick(t, &c) == DR_ECO_COAST) seen = 1; }
        CHECK(seen && dr_eco.coast_pct > 0);
        c.consumption_now_tenths = 60;
        /* no gear data: rpm over 2500 is the wrong gear */
        c.gear_valid = 0; c.rpm = 3200; t += 60000; dr_eco_tick(t, &c);
        seen = 0;
        for (k = 0; k < 8; k++) { t += 500; if (dr_eco_tick(t, &c) == DR_ECO_RPM) seen = 1; }
        CHECK(seen);
        c.rpm = 1800;
        /* standing with the engine running for 90 s: one tip */
        c.speed_tenths = 0; seen = 0;
        for (k = 0; k < 200; k++) { t += 500; if (dr_eco_tick(t, &c) == DR_ECO_IDLE) seen++; }
        CHECK(seen == 1);
        /* the score goes into the trip log at ignition off */
        k = dr_eco.score;
        CHECK(k > 0 && k <= 100);
        dr_trip_count = 0;
        c.trip_valid = 1; c.trip_km = 10; c.trip_min = 12; c.consumption_avg_tenths = 55;
        dr_trip_tick(&c, 1, 2, 7, 30, 0);
        c.trip_km = 30; c.trip_min = 40;
        dr_trip_tick(&c, 1, 2, 7, 30, 0);
        c.ignition = 0;
        CHECK(dr_trip_tick(&c, 1, 2, 7, 30, 0) == 1 && dr_trips[0].eco == k);
        CHECK(dr_trips_format(buf, sizeof buf) > 0 && strstr(buf, "|0|") != NULL);
        CHECK(dr_trips_parse(buf) == 1 && dr_trips[0].eco == k);
        CHECK(dr_trips_parse("T|1|2|7|30|20|28|55|0\r\n") == 1 && dr_trips[0].eco == -1);   /* old lines */
        dr_eco_tick(t + 500, &c);
        CHECK(dr_eco.hint == 0);
        /* derived acceleration without 0x367: +20 km/h in one second */
        c = on_car(); c.speed_valid = 1; c.speed_tenths = 300; c.rpm_valid = 1; c.rpm = 1500;
        t += 10000; dr_eco_tick(t, &c);
        t += 1000; c.speed_tenths = 500; dr_eco_tick(t, &c);
        t += 1000; dr_eco_tick(t, &c);
        CHECK(dr_eco.score == -1);                               /* a new drive after the ignition was off */
    }

    printf("drive: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
