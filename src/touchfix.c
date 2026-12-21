/* touchfix - see touchfix.h */
#include "touchfix.h"
#include <stdlib.h>
#include <string.h>

#define LAST 6
static struct { int x[LAST], n, coarse, sum, samples; } s;

void touchfix_reset(void) { memset(&s, 0, sizeof s); }
int touchfix_coarse(void) { return s.coarse; }
int touchfix_mean(void) { return s.samples ? s.sum / s.samples : 0; }

static int node(int x)                  /* number of the grid point x lies on, -1 = between them */
{
    int k = (x * 10 - 40 + 392) / 785, at;
    if (k < 0 || k > 6) return -1;
    at = (40 + k * 785) / 10;
    return abs(x - at) <= 4 ? k : -1;
}

int touchfix_down(int x)
{
    int k, on = 0, points = 0;
    s.sum = x; s.samples = 1;
    s.x[s.n++ % LAST] = x;
    if (s.n < LAST) return s.coarse;
    for (k = 0; k < LAST; k++) {
        int p = node(s.x[k]);
        if (p >= 0) { on++; points |= 1 << p; }
    }
    /* the same button tapped again and again is no proof: two different grid points at least */
    if (!s.coarse && on >= 5 && (points & (points - 1))) s.coarse = 1;
    else if (s.coarse && on <= 3) s.coarse = 0;
    return s.coarse;
}

void touchfix_move(int x) { if (s.samples < 200) { s.sum += x; s.samples++; } }

int touchfix_score(int x, int bx, int bw)
{
    int mid = bx + bw / 2, half = bw / 2 - 40, d;
    if (bx > x + TOUCHFIX_REACH || bx + bw < x - TOUCHFIX_REACH) return -1;
    if (half < 0) half = 0;             /* people aim at the middle; wide things are hit anywhere but at the very edge */
    d = abs(x - mid) - half;
    return (d < 0 ? 0 : d) + bw / 8;    /* of two that fit, the smaller one is on top or was aimed at */
}
