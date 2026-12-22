/*
 * ui.h — canvas drawing primitives.
 *
 * The canvas is 8bpp grayscale, exactly like /dev/fb0: 0 = black, 255 = white.
 * Glyphs arrive from the font layer as 8bpp coverage masks, so blending is
 * one multiply per pixel and no dithering is needed.
 */

#ifndef LR_UI_H
#define LR_UI_H

#include "font.h"
#include "lr.h"

typedef struct {
    unsigned char *px;
    int w;
    int h;
    unsigned char ink;   /* colour glyphs blend to; 0 = black, 220 = night mode */
    unsigned char paper; /* nominal background, for callers that clear */
} lr_canvas;

/* Shared shelf typography sizes: the list title face and its smaller
 * author/progress subtitle face (also used by the reader header). */
int lr_shelf_px_for(int font_px);
int lr_shelf_small_px_for(int shelf_px);

void lr_canvas_init(lr_canvas *c, unsigned char *px, int w, int h);
void lr_canvas_clear(lr_canvas *c, unsigned char v);
void lr_canvas_set_ink(lr_canvas *c, unsigned char ink);

/* Filled rectangle, clipped to the canvas. */
void lr_canvas_fill_rect(lr_canvas *c, int x, int y, int w, int h,
                         unsigned char v);
void lr_canvas_hline(lr_canvas *c, int x, int y, int w, int thickness,
                     unsigned char v);
/* Filled disc with 4x4 coverage blending, for round UI bullets. */
void lr_canvas_fill_circle(lr_canvas *c, int cx, int cy, int r,
                           unsigned char v);

/* Width in pixels of a byte range of UTF-8 text. */
int lr_measure(lr_font *f, const char *s, size_t start, size_t end);

/* Draw one glyph with its left edge at pen_x and its baseline at y. */
void lr_draw_glyph(lr_canvas *c, lr_font *f, int pen_x, int baseline,
                   uint32_t cp);

/* Draw a UTF-8 run [start, end) starting at x with its baseline at y.
 *
 * target_w > 0 justifies the run to exactly that width, except for the last
 * line of a paragraph (pass 0 there). Returns the drawn advance.
 */
int lr_draw_run(lr_canvas *c, lr_font *f, int x, int baseline, const char *s,
                size_t start, size_t end, int target_w);

/* Single-line helpers. */
int lr_draw_text(lr_canvas *c, lr_font *f, int x, int baseline, const char *s);
int lr_draw_text_right(lr_canvas *c, lr_font *f, int right, int baseline,
                       const char *s);
int lr_draw_text_center(lr_canvas *c, lr_font *f, int cx, int baseline,
                        const char *s);

/* Width of the longest prefix of s that fits in maxw. When the string has to
 * be cut, *cut is 1 and an ellipsis should follow; the returned width is the
 * prefix alone. */
int lr_fit_prefix(lr_font *f, int maxw, const char *s, size_t *bytes, int *cut);

/* Draw with "…" clipped at maxw. */
void lr_draw_fit(lr_canvas *c, lr_font *f, int x, int baseline, int maxw,
                 const char *s);
void lr_draw_fit_right(lr_canvas *c, lr_font *f, int right, int baseline,
                       int maxw, const char *s);
void lr_draw_fit_center(lr_canvas *c, lr_font *f, int cx, int baseline,
                        int maxw, const char *s);

#endif /* LR_UI_H */
