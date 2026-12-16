/*
 * image.h — JPEG/PNG/GIF/BMP to the panel's 8bpp grey, for covers and
 * chapter illustrations.
 *
 * Decoding is done once at chapter load; the decoded bitmap is kept in RAM
 * and drawn scaled to the current text width, so a font/margin change does
 * not need another network round trip. Raw compressed bytes are cached under
 * cache/books/<id>/ by cache.c, which is what makes illustrations work
 * offline.
 */

#ifndef LR_IMAGE_H
#define LR_IMAGE_H

#include "lr.h"
#include "ui.h"

typedef struct {
    int w;
    int h;
    unsigned char *px;    /* luminance, w*h */
    unsigned char *alpha; /* w*h, or NULL when every pixel is opaque */
} lr_image;

/* Decodes data and scales it to fit max_w x max_h, preserving the aspect
 * ratio. Returns 0 on success and fills out; out is left zeroed on failure. */
int lr_image_decode(const unsigned char *data, size_t len, int max_w,
                    int max_h, lr_image *out);

void lr_image_free(lr_image *img);

/* Height after fitting img into width, capped by max_h. */
int lr_image_fit_height(const lr_image *img, int width, int max_h);

/* Draws img centred in a width-wide column at y, scaled to fit both width and
 * max_h. Transparent pixels blend with what is already on the canvas (the
 * paper colour), so PNG illustrations do not get a white box on sepia/night.
 */
void lr_image_draw_fit(lr_canvas *c, const lr_image *img, int x, int y,
                       int width, int max_h);

#endif /* LR_IMAGE_H */
