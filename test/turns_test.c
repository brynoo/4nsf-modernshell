/* turns_test map lat0 lon0 lat1 lon1 [routes]: random routes inside the box; how the turns are named, by the angle the car
 * really turns. Prints old name (25 m rule) against new name, and examples to look at on a map. */
#include "../src/map.h"
#include "../src/ui.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static const char *N[] = { "-", "straight", "slight L", "left", "sharp L", "slight R", "right", "sharp R", "uturn", "round", "keep L", "keep R", "arrive", "exit L", "exit R" };
static int cnt[15][15], merged, shown[15][15], verbose;
void nav_test_man(int type, float a, float whole, int more, double x, double y)
{
    float b = fabsf(a);
    int old = b < 20 ? type : b < 45 ? (a < 0 ? 2 : 5) : b < 135 ? (a < 0 ? 3 : 6) : b < 170 ? (a < 0 ? 4 : 7) : 8;
    if (type >= 10) old = type;
    cnt[old][type]++;
    if (more > 0) merged++;
    if (old != type && shown[old][type]++ < verbose) {
        double la, lo; map_merc_to_geo(x, y, &la, &lo);
        printf("  %-8s -> %-8s at 25 m %4.0f, whole %4.0f, pieces %d   %.5f,%.5f\n", N[old], N[type], a, whole, more, la, lo);
    }
}
int main(int c, char **v)
{
    double a, b, d, e; int k, n, ok = 0, i, j;
    if (c < 6 || map_load(v[1])) return 2;
    a = atof(v[2]); b = atof(v[3]); d = atof(v[4]); e = atof(v[5]); n = c > 6 ? atoi(v[6]) : 200; verbose = c > 7 ? atoi(v[7]) : 4;
    srand(7);
#define RND(p, q) ((p) + ((q) - (p)) * (rand() / (double)RAND_MAX))
    for (k = 0; k < n; k++) {
        double x0, y0, x1, y1;
        map_geo_to_merc(RND(a, d), RND(b, e), &x0, &y0); map_geo_to_merc(RND(a, d), RND(b, e), &x1, &y1);
        if (!route_to(x0, y0, x1, y1, "t")) ok++;
    }
    printf("%d routes, %d turns over more than one node\n", ok, merged);
    for (i = 0; i < 15; i++) for (j = 0; j < 15; j++) if (cnt[i][j]) printf("%-9s -> %-9s %6d\n", N[i], N[j], cnt[i][j]);
    return 0;
}
