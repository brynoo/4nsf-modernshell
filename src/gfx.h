/* gfx - small software renderer for a 480x272 screen.
 * Draws into a 32-bit 0xRRGGBB framebuffer with anti-aliased shapes and TrueType text.
 * Platform code (Windows CE or the Mac preview) only has to show the framebuffer. */
#ifndef GFX_H_INCLUDED
#define GFX_H_INCLUDED

#include <stdint.h>

#define GFX_W 480
#define GFX_H 272

typedef uint32_t color_t;               /* 0xRRGGBB */

extern color_t gfx_fb[GFX_W * GFX_H];

/* fonts: one TrueType file per weight */
enum { FONT_REGULAR, FONT_MEDIUM, FONT_SEMIBOLD, FONT_BOLD, FONT_COUNT };

int  gfx_set_font(int font, const unsigned char *ttf_data); /* data must stay alive; 0 = ok */

void gfx_clear(color_t c);
/* light theme (see gfx.c): colours of drawing calls are turned around; gfx_keep(1) .. gfx_keep(0) draws as given */
void gfx_theme(int light);
int  gfx_theme_light(void);
void gfx_keep(int on);
color_t gfx_th(color_t c);                 /* the colour as it will be drawn */
void gfx_fill_rect(int x, int y, int w, int h, color_t c);
void gfx_set_clock(unsigned (*fn)(void));
const char *gfx_cost_text(void);              /* time per kind of drawing since the last call */   /* ms clock for the cost counters */
void gfx_stats(unsigned *blend_px, unsigned *fill_px, unsigned *glyphs, unsigned *glyph_ms);   /* since the last call */
void gfx_opacity(float a);              /* shapes drawn after this: 0..1, 1 = solid (text too if not reset) */
void gfx_round_rect(float x, float y, float w, float h, float r, color_t c);
void gfx_circle(float cx, float cy, float r, color_t c);

/* clipping for every drawing call (scrolling lists) */
void gfx_clip(int x, int y, int w, int h);
void gfx_noclip(void);

/* colours and images */
color_t gfx_mix(color_t a, color_t b, float t);                       /* a..b, t 0..1 */
void gfx_vgradient(int x, int y, int w, int h, color_t top, color_t bottom);
void gfx_image(int x, int y, int w, int h, const color_t *px, float radius); /* rounded corners */
color_t gfx_average(const color_t *px, int n);

/* text: y is the top of the line box; size in px like CSS font-size */
float gfx_text_width(int font, float size, const char *utf8);
float gfx_text(int font, float size, float x, float y, color_t c, const char *utf8);
/* draws text cut to max_w with an ellipsis if needed; returns drawn width */
float gfx_text_fit(int font, float size, float x, float y, float max_w, color_t c, const char *utf8);
float gfx_line_height(float size);       /* ~1.2 * size */

/* icons: a 24x24 design grid (like the SVG viewBox) drawn at (x, y) with the given pixel size.
 * Shapes accumulate coverage; icon_end blends once, so overlapping strokes stay even. */
/* icon_key(k) before icon_begin: the following icon(s) are cached under k (one entry per
 * icon_begin..icon_end layer); icon_key(0) afterwards. Same k = same shapes, size and stroke. */
void icon_key(unsigned key);
void icon_begin(float x, float y, float size, float stroke_width);
void icon_line(float x0, float y0, float x1, float y1);
void icon_polyline(const float *xy, int points);
void icon_ring(float cx, float cy, float r);
void icon_arc(float cx, float cy, float r, float a0_deg, float a1_deg);
void icon_rect_stroke(float x, float y, float w, float h, float r);
void icon_fill_poly(const float *xy, int points);
void icon_fill_rect(float x, float y, float w, float h);
void icon_fill_circle(float cx, float cy, float r);
void icon_end(color_t c);

#endif
