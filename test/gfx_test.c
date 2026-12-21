/* Checks that the fast rounded rectangle draws the same pixels as the exact one. */
#include "../src/gfx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void gfx_round_rect_ref(float x, float y, float w, float h, float r, color_t c);

int main(void)
{
    static color_t a[GFX_W * GFX_H];
    int t, worst = 0, k;
    srand(7);
    for (t = 0; t < 3000; t++) {
        float x = (float)(rand() % 500) - 10 + (rand() % 4) * 0.25f, y = (float)(rand() % 290) - 10 + (rand() % 4) * 0.25f;
        float w = 1 + rand() % 300 + (rand() % 4) * 0.25f, h = 1 + rand() % 200 + (rand() % 4) * 0.25f;
        float r = (float)(rand() % 40) + (rand() % 4) * 0.25f;
        color_t c = (color_t)rand() & 0xFFFFFF;
        gfx_clear(0x102030);
        gfx_round_rect_ref(x, y, w, h, r, c);
        memcpy(a, gfx_fb, sizeof a);
        gfx_clear(0x102030);
        gfx_round_rect(x, y, w, h, r, c);
        for (k = 0; k < GFX_W * GFX_H; k++) {
            int d0 = abs((int)((a[k] >> 16) & 255) - (int)((gfx_fb[k] >> 16) & 255));
            int d1 = abs((int)((a[k] >> 8) & 255) - (int)((gfx_fb[k] >> 8) & 255));
            int d2 = abs((int)(a[k] & 255) - (int)(gfx_fb[k] & 255));
            int d = d0 > d1 ? d0 : d1;
            if (d2 > d) d = d2;
            if (d > worst) {
                worst = d;
                printf("case %d (%.2f %.2f %.2f %.2f r%.2f) pixel %d,%d differs by %d\n", t, x, y, w, h, r, k % GFX_W, k / GFX_W, d);
            }
        }
    }
    printf("largest difference: %d (of 255)\n", worst);
    return worst > 2;
}
