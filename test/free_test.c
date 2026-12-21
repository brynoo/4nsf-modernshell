/* A drive WITHOUT a route on a real map (Mac): is every fixed speed camera on the way announced in time, and does it stay
 * quiet about those beside the road? usage: free_test map cameras.bin from_lat from_lon to_lat to_lon */
#include "../src/gfx.h"
#include "../src/ui.h"
#include "../src/map.h"
#include "../src/voice.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void nav_test_route(double lat, double lon, const char *name);
void nav_test_free(void);
int nav_test_hazard(int *kind, int *dist);
void preview_set_ms(unsigned ms);
int preview_load_fonts(const char *dir);

int main(int argc, char **argv)
{
    const double *xy;
    double *px, x, y, lat, lon;
    int n, i, seg = 0, k, on_way = 0, warned = 0, early = 0, shown = 0;
    unsigned ms = 1000000;
    static struct { double lat, lon; int first_m, min_m; } c[200];
    if (argc < 7 || map_load(argv[1]) || cam_load(argv[2]) || preview_load_fonts("third_party/inter-subset")) return 2;
    voice_init("build/voice/");
    ui.pos_lat = atof(argv[3]); ui.pos_lon = atof(argv[4]); ui.pos_valid = 1;
    ui.now_ms = ms; preview_set_ms(ms); ui.pos_ms = ms; ui_tick();
    nav_test_route(atof(argv[5]), atof(argv[6]), "Test");
    if (!route.active) { printf("no route\n"); return 1; }
    n = route_points(&xy);
    px = malloc(2 * n * sizeof *px); memcpy(px, xy, 2 * n * sizeof *px);
    nav_test_free();
    x = px[0]; y = px[1];
    for (i = 0; i < 20000 && seg < n - 1; i++) {
        double v = 60 / 3.6, step, cl, ox = x, oy = y;
        camera_t near_c[32];
        int kind, dist, m;
        map_merc_to_geo(x, y, &lat, &lon); cl = cos(lat * 3.14159265 / 180); step = v / cl;
        while (step > 0 && seg < n - 1) {
            double dx = px[2 * seg + 2] - x, dy = px[2 * seg + 3] - y, d = sqrt(dx * dx + dy * dy);
            if (d > step) { x += dx * step / d; y += dy * step / d; step = 0; } else { x = px[2 * seg + 2]; y = px[2 * seg + 3]; step -= d; seg++; }
        }
        map_merc_to_geo(x, y, &lat, &lon);
        ms += 1000; ui.now_ms = ms; preview_set_ms(ms); ui.pos_lat = lat; ui.pos_lon = lon; ui.pos_ms = ms;
        ui.car.speed_valid = 1; ui.car.speed_tenths = 600;
        ui.pos_motion = 1; ui.pos_kmh = 60; ui.pos_course = (float)(atan2(x - ox, y - oy) * 180 / 3.14159265); if (ui.pos_course < 0) ui.pos_course += 360;
        ui_tick(); voice_tick(); (void)ui_frame();
        m = cam_near(lat, lon, 900, near_c, 32);
        for (k = 0; k < m; k++) {
            int q, d = (int)(hypot((near_c[k].lat - lat) * 111320, (near_c[k].lon - lon) * 111320 * cl));
            for (q = 0; q < on_way && (c[q].lat != near_c[k].lat || c[q].lon != near_c[k].lon); q++) {}
            if (q == on_way) { if (q == 200) continue; on_way++; c[q].lat = near_c[k].lat; c[q].lon = near_c[k].lon; c[q].min_m = 99999; c[q].first_m = -1; }
            if (d < c[q].min_m) c[q].min_m = d;
            if (nav_test_hazard(&kind, &dist) && kind == 100 && c[q].first_m < 0 && abs(dist - d) < 60 + d / 3) c[q].first_m = dist;
        }
    }
    for (k = 0; k < on_way; k++) if (c[k].min_m <= 20) { early++; warned += c[k].first_m >= 200; if (c[k].first_m < 200) printf("camera passed at %d m, first shown at %d m\n", c[k].min_m, c[k].first_m); } else shown += c[k].first_m >= 0;
    printf("%d s driven, cameras on the way %d, shown in time %d, beside the way %d (shown %d)\n", i, early, warned, on_way - early, shown);
    free(px);
    return 0;
}
