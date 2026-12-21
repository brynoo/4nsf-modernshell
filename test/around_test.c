/* around_test map lat0 lon0 lat1 lon1 [n]: random routes; a closure, a small and a big delay in the middle - does the new
 * route avoid what it should? Then driving without a route: which points near the car count as "ahead on my road"? */
#include "../src/ui.h"
#include "../src/map.h"
#include "../src/esplink.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
void nav_test_route(double lat, double lon, const char *name);
void preview_set_ms(unsigned ms);
static unsigned ms = 1000000;
static void at(double x, double y, int kmh)
{
    double la, lo; map_merc_to_geo(x, y, &la, &lo);
    ms += 1000; ui.now_ms = ui.pos_ms = ms; preview_set_ms(ms); ui.pos_lat = la; ui.pos_lon = lo; ui.pos_valid = 1;
    ui.car.speed_valid = 1; ui.car.speed_tenths = kmh * 10; ui_tick();
}
static double cpu(void) { return clock() * 1000.0 / CLOCKS_PER_SEC; }
int main(int c, char **v)
{
    double a, b, d, e; int k, n, run, closed_ok = 0, closed_n = 0, small_same = 0, big_new = 0, big_n = 0, longer = 0;
    if (c < 6 || map_load(v[1])) return 2;
    a = atof(v[2]); b = atof(v[3]); d = atof(v[4]); e = atof(v[5]); n = c > 6 ? atoi(v[6]) : 40;
    srand(11); esp_init();
#define RND(p, q) ((p) + ((q) - (p)) * (rand() / (double)RAND_MAX))
    for (run = 0; run < n; run++) {
        int kind;
        double x0, y0, la = RND(a, d), lo = RND(b, e), tl = RND(a, d), tn = RND(b, e);
        for (kind = 0; kind < 3; kind++) {
            double p[6]; int m0, s0, left; esp_traffic_t *t = esp.trf;
            esp.trf_count = 0; ms += 200000;
            map_geo_to_merc(la, lo, &x0, &y0); at(x0, y0, 0);
            nav_test_route(tl, tn, kind == 0 ? "a" : kind == 1 ? "b" : "c");
            if (!route.active || route.left_m < 3000) break;
            m0 = route.left_m; s0 = route.left_s;
            if (route_sample(m0 / 2, 100, p, 3) < 2) break;
            memset(t, 0, sizeof *t);
            map_merc_to_geo(p[0], p[1], &t->lat, &t->lon); map_merc_to_geo(p[2], p[3], &t->lat2, &t->lon2);
            t->kind = kind == 0 ? 10 : 1; t->delay_min = kind == 1 ? 1 : kind == 2 ? 25 : 0; t->length_m = 300;
            esp.trf_count = 1;
            { double q[4]; route_sample(0, 10, q, 2); at(q[0], q[1], 0); at(q[0], q[1], 0); at(q[0], q[1], 0); at(q[0], q[1], 0); }
            left = route_ahead(p[0], p[1], 20) >= 0 && route_ahead(p[2], p[3], 20) >= 0;
            if (kind == 0) { closed_n++; closed_ok += !left; if (left) printf("  closed, still on it: %d m route (%.5f,%.5f)\n", m0, t->lat, t->lon); else longer += route.left_m - m0; }
            if (kind == 1) small_same += left;
            if (kind == 2) { big_n++; big_new += !left; }
            (void)s0;
        }
    }
    printf("closed road avoided %d of %d (on average %d m longer); 1 minute: stayed %d; 25 minutes: avoided %d of %d\n", closed_ok, closed_n, closed_ok ? longer / closed_ok : 0, small_same, big_new, big_n);
    /* free driving along routes: points on the way count, points 60 m beside it do not */
    {
        int on = 0, on_hit = 0, off = 0, off_hit = 0, builds = 0; double worst = 0, sum = 0;
        for (run = 0; run < n; run++) {
            static double p[2 * 600]; double x0, y0, x1, y1; int m, i;
            map_geo_to_merc(RND(a, d), RND(b, e), &x0, &y0); map_geo_to_merc(RND(a, d), RND(b, e), &x1, &y1);
            if (route_to(x0, y0, x1, y1, "t")) continue;
            m = route_sample(0, 14, p, 600);
            for (i = 3; i + 30 < m; i++) {
                double dx = p[2 * i + 2] - p[2 * i - 2], dy = p[2 * i + 3] - p[2 * i - 1], l = sqrt(dx * dx + dy * dy), t0; float cr = (float)(atan2(dx, dy) * 180 / 3.14159265); int q;
                if (cr < 0) cr += 360;
                ms += 1000; preview_set_ms(ms); t0 = cpu(); map_ahead_update(p[2 * i], p[2 * i + 1], cr, 50); t0 = cpu() - t0; sum += t0; builds++; if (t0 > worst) worst = t0;
                if (l < 1 || i % 10) continue;
                q = map_ahead(p[2 * i + 20], p[2 * i + 21], 30); on++; on_hit += q > 60 && q < 260;        /* 140 m on: the turn may come first */
                q = map_ahead(p[2 * i + 20] + 60 / 0.6 * dy / l, p[2 * i + 21] - 60 / 0.6 * dx / l, 30); off++; off_hit += q >= 0;
            }
        }
        printf("free: 140 m ahead on the way found %d of %d; 60 m beside the road wrongly %d of %d; update mean %.3f ms, worst %.1f ms\n", on_hit, on, off_hit, off, sum / (builds ? builds : 1), worst);
    }
    return 0;
}
