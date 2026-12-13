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
} lr_canvas;

void lr_canvas_init(lr_canvas *c, unsigned char *px, int w, int h);
void lr_canvas_clear(lr_canvas *c, unsigned char v);

/* Filled rectangle, clipped to the canvas. */
void lr_canvas_fill_rect(lr_canvas *c, int x, int y, int w, int h,
                         unsigned char v);
void lr_canvas_hline(lr_canvas *c, int x, int y, int w, int thickness,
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

#endif /* LR_UI_H */
