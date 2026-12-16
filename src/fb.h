/*
 * fb.h — framebuffer output with MXCFB e-ink updates.
 *
 * The canvas is a plain 8bpp grayscale buffer (0 = black, 255 = white). We
 * blit it into the framebuffer and then ask the driver to refresh either a
 * region with a fast waveform or the whole screen with GC16 to clear ghosting.
 */

#ifndef LR_FB_H
#define LR_FB_H

#include "lr.h"

typedef struct {
    int fd;
    unsigned char *mem;
    size_t mem_len;
    int w;
    int h;
    int line_len;
    int bpp;
    uint32_t marker;
} lr_fb;

/* NOTE: w/h below are the *display* size, which on KPW3 is 1072x1448. */
int lr_fb_open(lr_fb *fb, const char *path);
void lr_fb_close(lr_fb *fb);

/* Copy a w*h 8bpp canvas into the framebuffer at (x, y). */
void lr_fb_blit(lr_fb *fb, const unsigned char *canvas, int x, int y, int w,
                int h);

/* Refresh a region. full != 0 uses GC16 with a full update (clear ghosting);
 * otherwise the grayscale fast waveform with a partial update (page turns). */
int lr_fb_update(lr_fb *fb, int x, int y, int w, int h, int full);

/* Bring-up helper: probe which waveforms/ioctl structs the driver accepts. */
int lr_fb_selftest(const char *path);

void lr_canvas_fill(unsigned char *canvas, int w, int h, unsigned char v);

#endif /* LR_FB_H */
