/* Drives along routes on a real map file (Mac): when is what spoken, does leaving the route give one
 * new route, how good is the arrival time, how long does a picture take.
 * usage: nav_test map from_lat from_lon to_lat to_lon [time factor of the driver]
 * Linked with preview_mac.c (its main renamed), so it runs the same ui.c as the unit. */
#include "../src/gfx.h"
#include "../src/ui.h"
#include "../src/map.h"
#include "../src/voice.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void nav_test_route(double lat, double lon, const char *name);
void nav_test_glide(double m, float turn);
void preview_set_ms(unsigned ms);
int preview_load_fonts(const char *dir);
static double cpu_ms(void) { struct timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int main(int argc, char **argv)
{
    double fx, fy, x, y, lat, lon, *px, sum = 0, worst = 0, total, done = 0;
    const double *xy;
    unsigned ms = 1000000, t0;
    int n, k, frames = 0, seg = 0, missed = 0, rer0, first_eta = 0, last_print = -999, i;
    float factor = argc > 6 ? (float)atof(argv[6]) : 1;
    double t, tta[4000]; int said_eta[4000], ne = 0, alone = 0, alone_bad = 0;
    if (argc < 6 || map_load(argv[1])) return 2;
    if (preview_load_fonts("third_party/inter-subset")) return 3;
    voice_init("build/voice/");
    ui.pos_lat = atof(argv[2]); ui.pos_lon = atof(argv[3]); ui.pos_valid = 1;
    ui.now_ms = ms; preview_set_ms(ms); ui.pos_ms = ms; ui_tick();
    t = cpu_ms();
    nav_test_route(atof(argv[4]), atof(argv[5]), "Test");
    printf("route: %d m, %d s, %u nodes, %.0f ms here\n", route.left_m, route.left_s, map_route_settled(), cpu_ms() - t);
    if (!route.active) { printf("no route\n"); return 1; }
    n = route_points(&xy);
    px = malloc(2 * n * sizeof *px); memcpy(px, xy, 2 * n * sizeof *px);
    total = route.left_m; first_eta = route.left_s; t0 = ms; rer0 = route.reroutes;
    x = px[0]; y = px[1];
    for (i = 0; i < 40000 && !route.arrived && seg < n - 1; i++) {     /* one fix a second */
        double v, step, sc;
        int lim = route.maxspeed, kmh;
        kmh = route.motorway ? (lim == 255 || !lim ? 118 : lim * 0.92) : lim == 255 || !lim ? 45 : lim > 70 ? lim * 0.8 : lim * 0.64;
        kmh = (int)(kmh / factor); v = kmh / 3.6;
        map_merc_to_geo(x, y, &lat, &lon); sc = cos(lat * 3.14159265 / 180);
        step = v / sc;
        while (step > 0 && seg < n - 1) {
            double dx = px[2 * seg + 2] - x, dy = px[2 * seg + 3] - y, d = sqrt(dx * dx + dy * dy);
            if (d > step) { x += dx * step / d; y += dy * step / d; step = 0; } else { x = px[2 * seg + 2]; y = px[2 * seg + 3]; step -= d; seg++; }
        }
        done += v;
        map_merc_to_geo(x + (rand() % 9 - 4), y + (rand() % 9 - 4), &lat, &lon);
        ms += 1000; ui.now_ms = ms; preview_set_ms(ms);
        ui.pos_lat = lat; ui.pos_lon = lon; ui.pos_ms = ms; ui.car.speed_valid = 1; ui.car.speed_tenths = kmh * 10;
        ui_tick(); voice_tick();
        t = cpu_ms(); ui_draw(); t = cpu_ms() - t; sum += t; frames++; if (t > worst) worst = t;
        if (i == 400 || i == 800) {          /* a while on the start page, then back to the navigation */
            int ty = i == 400 ? 240 : 78;
            ui_touch_down(38, ty); ui_touch_up(38, ty); ui_draw();
            printf("screen %d\n", ui_screen());
        }
        if (i % 10 == 5) {                   /* the map alone over the last picture = everything drawn */
            static color_t part[GFX_W * GFX_H];
            int gx, gy, gw, gh, q, bad = 0;
            nav_test_glide(1.5, i % 20 == 5 ? 0.7f : 0);
            if (ui_draw_map(&gx, &gy, &gw, &gh)) {
                memcpy(part, gfx_fb, sizeof part);
                ui_draw();
                for (q = 0; q < GFX_W * GFX_H; q++) bad += part[q] != gfx_fb[q];
                alone++;
                if (bad) { if (!alone_bad++) printf("FAIL map alone: %d pixels differ at %d s\n", bad, i); }
            }
        }
        if (i % 30 == 0 && ne < 4000) { tta[ne] = i; said_eta[ne++] = route.left_s; }
        if (i - last_print >= 300) { last_print = i; }
    }
    printf("end: %s after %d s (first said %d s), reroutes %d, missed %d\n", route.arrived ? "arrived" : "NOT arrived", i, first_eta, route.reroutes - rer0, missed);
    for (k = 0; k < ne; k += ne / 8 + 1) printf("eta: at %.0f s said %d s left, real %.0f s, error %+.1f %%\n", tta[k], said_eta[k], i - tta[k], 100 * (said_eta[k] - (i - tta[k])) / (i - tta[k] + 1));
    printf("map alone: %d pictures, %d different from the whole picture\n", alone, alone_bad);
    printf("picture: %.2f ms mean, %.2f ms worst (%d)\n", sum / frames, worst, frames);
    (void)fx; (void)fy; (void)t0; (void)total; free(px);
    return 0;
}
