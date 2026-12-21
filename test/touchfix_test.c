/* the taps of the device log: first the good phase, then the coarse one */
#include "../src/touchfix.h"
#include <stdio.h>
static const int good[] = { 29,443,20,29,312,25,22,209,230,37,445,4,187,123,216,243,82,416,422,175,94,107,147,401,428,185,428,217,217,162,277,83,366,384 };
static const int bad[] = { 2,82,3,318,4,2,4,318,240,2,82,32,324,4,437,160,239,160,160,161,4,241,239,3,239,471,479,3,160,3,161,4,3,83 };
static int best(int x, const int (*b)[2], int n) { int k, r = -1, s = 1 << 20; for (k = 0; k < n; k++) { int v = touchfix_score(x, b[k][0], b[k][1]); if (v >= 0 && v < s) { s = v; r = k; } } return r; }
int main(void)
{
    static const int dash[][2] = { { 0, 68 }, { 80, 240 }, { 129, 36 }, { 235, 36 }, { 332, 136 } };     /* dock, card, previous, next, right card */
    static const int rows[][2] = { { 0, 68 }, { 80, 388 } };
    static const int back[][2] = { { 0, 68 }, { 80, 36 } };
    int k, fail = 0, on = 0;
#define CHECK(c) do { if (!(c)) { printf("touchfix: FAILED line %d: %s\n", __LINE__, #c); fail++; } } while (0)
    for (k = 0; k < (int)(sizeof good / sizeof *good); k++) CHECK(!touchfix_down(good[k]));
    for (k = 0; k < (int)(sizeof bad / sizeof *bad); k++) on += touchfix_down(bad[k]);
    CHECK(on >= 26);
    printf("touchfix: coarse noticed for %d of %d taps\n", on, k);
    for (k = 0; k < 10; k++) touchfix_down(147 + 13 * k);
    CHECK(!touchfix_coarse());
    touchfix_reset();
    for (k = 0; k < 12; k++) CHECK(!touchfix_down(239));             /* one button again and again */
    touchfix_down(4); touchfix_move(82); touchfix_move(4); touchfix_move(82); CHECK(touchfix_mean() == 43);
    CHECK(best(82, dash, 5) == 0);                                   /* phone icon in the dock, came as 82 */
    CHECK(best(160, dash, 5) == 2 && best(239, dash, 5) == 3);       /* previous / next */
    CHECK(best(396, dash, 5) == 4 && best(4, dash, 5) == 0);
    CHECK(best(160, rows, 2) == 1 && best(82, back, 2) == 1);
    printf("touchfix: %s\n", fail ? "FAILED" : "ok");
    return fail;
}
