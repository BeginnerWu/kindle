/*
 * screen.h — framebuffer, font and touch, opened once for the whole app.
 *
 * P1.0 opened these inside the reading loop. With a shelf and a toc screen in
 * front of it, the touch device in particular must be opened exactly once:
 * two readers on /dev/input/event1 would split the gesture stream.
 */

#ifndef LR_SCREEN_H
#define LR_SCREEN_H

#include "config.h"
#include "fb.h"
#include "font.h"
#include "touch.h"
#include "ui.h"

typedef struct {
    lr_fb fb;
    lr_touch touch;
    int touch_open;
    lr_font *font;
    unsigned char *canvas;
    lr_canvas cv;
    char font_path[512];
    int font_px;
    float line_height;
    int line_h;
    int no_cjk; /* a font was found, but it cannot draw Chinese */
} lr_screen;

/* 0 on success, 1 when there is no framebuffer, 2 when no font at all. Touch
 * is optional: check s->touch_open. */
int lr_screen_open(lr_screen *s, lr_config *cfg);
void lr_screen_close(lr_screen *s);

/* Reopens the face at px, keeping the current one on failure. */
int lr_screen_set_font(lr_screen *s, int px);

void lr_screen_present(lr_screen *s, int full);
/* Update only a dirty region (used by download progress bars). */
void lr_screen_present_rect(lr_screen *s, int x, int y, int w, int h, int full);

/* Two centred lines, clipped to the screen: used for loading, errors and the
 * first-run hint. */
void lr_screen_message(lr_screen *s, const char *l1, const char *l2);

/* Waits for one tap/long press (or timeout); used by the message screens. */
void lr_screen_wait_touch(lr_screen *s, int timeout_ms);

#endif /* LR_SCREEN_H */
