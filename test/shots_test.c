/* shots_test map from_lat from_lon to_lat to_lon outdir: drives the route and takes a picture 60 m ahead of and inside turns */
#include "../src/gfx.h"
#include "../src/ui.h"
#include "../src/map.h"
#include "../src/esplink.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void nav_test_route(double lat, double lon, const char *name);
void preview_set_ms(unsigned ms);
int preview_load_fonts(const char *dir);
void preview_shot(const char *path);
int main(int c, char **v)
{
    const double *xy; double *p, x, y, lat, lon; int n, seg = 0, i, shots = 0, last = -1, near = 0; unsigned ms = 1000000; char f[300];
    if (c < 7 || map_load(v[1]) || preview_load_fonts("third_party/inter-subset")) return 2;
    ui.pos_lat = atof(v[2]); ui.pos_lon = atof(v[3]); ui.pos_valid = 1; ui.now_ms = ui.pos_ms = ms; preview_set_ms(ms); ui_tick();
    nav_test_route(atof(v[4]), atof(v[5]), "Test");
    if (!route.active) return 1;
    n = route_points(&xy); p = malloc(2 * n * sizeof *p); memcpy(p, xy, 2 * n * sizeof *p);
    x = p[0]; y = p[1];
    for (i = 0; i < 20000 && seg < n - 1 && shots < 14; i++) {
        double step = 10 / 0.6;
        while (step > 0 && seg < n - 1) {
            double dx = p[2 * seg + 2] - x, dy = p[2 * seg + 3] - y, d = sqrt(dx * dx + dy * dy);
            if (d > step) { x += dx * step / d; y += dy * step / d; step = 0; } else { x = p[2 * ++seg]; y = p[2 * seg + 1]; step -= d; }
        }
        map_merc_to_geo(x, y, &lat, &lon);
        ms += 1000; ui.now_ms = ui.pos_ms = ms; preview_set_ms(ms); ui.pos_lat = lat; ui.pos_lon = lon; ui.car.speed_valid = 1; ui.car.speed_tenths = 360;
        ui_tick(); ui_draw();
        if (route.man_index != last) { last = route.man_index; near = 0; }
        if (!near && route.next_m < 75 && route.next_type != MAN_ARRIVE && route.next_type != MAN_STRAIGHT) {
            near = 1; snprintf(f, sizeof f, "%s/turn%02d-type%d.png", v[6], shots++, route.next_type); preview_shot(f);
        }
    }
    printf("%d pictures\n", shots);
    return 0;
}
