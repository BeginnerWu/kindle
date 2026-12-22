#include "screen.h"

#include <time.h>

#include "power.h"

int lr_screen_open(lr_screen *s, lr_config *cfg)
{
    memset(s, 0, sizeof(*s));

    if (lr_fb_open(&s->fb, "/dev/fb0") != 0) {
        lr_log("screen: no framebuffer");
        return 1;
    }
    /* Draw straight into the mapped framebuffer: it is already the same
     * 8bpp layout as the canvas, and keeping a second full-screen copy only
     * doubles memory use and costs a full-screen memcpy on every present. */
    if (s->fb.bpp == 8 && s->fb.line_len == s->fb.w) {
        s->canvas = s->fb.mem;
    } else {
        s->canvas = lr_xmalloc((size_t)s->fb.w * (size_t)s->fb.h);
    }
    lr_canvas_init(&s->cv, s->canvas, s->fb.w, s->fb.h);

    if (!lr_font_find(cfg->font, 1, s->font_path, sizeof(s->font_path))) {
        s->no_cjk = 1;
        if (!lr_font_find(cfg->font, 0, s->font_path, sizeof(s->font_path))) {
            lr_log("screen: no usable font");
            if (s->canvas != s->fb.mem) {
                free(s->canvas);
            }
            s->canvas = NULL;
            lr_fb_close(&s->fb);
            return 2;
        }
    }
    s->font = lr_font_open(s->font_path, cfg->font_size);
    if (!s->font) {
        lr_log("screen: cannot open %s", s->font_path);
        if (s->canvas != s->fb.mem) {
            free(s->canvas);
        }
        s->canvas = NULL;
        lr_fb_close(&s->fb);
        return 2;
    }
    s->font_px = cfg->font_size;
    s->line_height = cfg->line_height;
    s->line_h = (int)((float)cfg->font_size * cfg->line_height + 0.5f);

    if (lr_touch_open(&s->touch, cfg->touch_device) == 0) {
        s->touch_open = 1;
    } else {
        lr_log("screen: touch unavailable on %s", cfg->touch_device);
    }
    lr_log("screen: font=%s size=%d touch=%d", s->font_path, s->font_px,
           s->touch_open);
    return 0;
}

void lr_screen_close(lr_screen *s)
{
    if (s->touch_open) {
        lr_touch_close(&s->touch);
        s->touch_open = 0;
    }
    lr_font_close(s->font);
    s->font = NULL;
    if (s->canvas && s->canvas != s->fb.mem) {
        free(s->canvas);
    }
    s->canvas = NULL;
    lr_fb_close(&s->fb);
}

int lr_screen_set_font(lr_screen *s, int px)
{
    lr_font *nf;

    if (px < 8) {
        px = 8;
    }
    if (px > 96) {
        px = 96;
    }
    if (px == s->font_px && s->font) {
        return 0;
    }
    nf = lr_font_open(s->font_path, px);
    if (!nf) {
        lr_log("screen: cannot reopen the font at %d px", px);
        return -1;
    }
    lr_font_close(s->font);
    s->font = nf;
    s->font_px = px;
    s->line_h = (int)((float)px * s->line_height + 0.5f);
    return 0;
}

void lr_screen_present(lr_screen *s, int full)
{
    if (s->cv.px != s->fb.mem) {
        lr_fb_blit(&s->fb, s->cv.px, 0, 0, s->cv.w, s->cv.h);
    }
    lr_fb_update(&s->fb, 0, 0, s->fb.w, s->fb.h, full);
}

void lr_screen_present_rect(lr_screen *s, int x, int y, int w, int h, int full)
{
    if (s->cv.px != s->fb.mem) {
        lr_fb_blit(&s->fb, s->cv.px, 0, 0, s->cv.w, s->cv.h);
    }
    lr_fb_update(&s->fb, x, y, w, h, full);
}

void lr_screen_message(lr_screen *s, const char *l1, const char *l2)
{
    int maxw = s->fb.w - 160;
    int cy = s->fb.h / 2;
    int base = cy - s->line_h / 2;

    lr_canvas_set_ink(&s->cv, 0);
    lr_canvas_clear(&s->cv, 255);
    if (l1) {
        lr_draw_fit_center(&s->cv, s->font, s->fb.w / 2, base, maxw, l1);
        base += s->line_h + s->line_h / 2;
    }
    if (l2) {
        lr_draw_fit_center(&s->cv, s->font, s->fb.w / 2, base, maxw, l2);
    }
    lr_screen_present(s, 1);
}

void lr_screen_wait_touch(lr_screen *s, int timeout_ms)
{
    struct timespec ts;
    int left = timeout_ms;

    if (s->touch_open) {
        lr_touch_ev ev;

        lr_touch_wait(&s->touch, timeout_ms, &ev);
        return;
    }
    while (left > 0) {
        int chunk = left > 250 ? 250 : left;

        ts.tv_sec = chunk / 1000;
        ts.tv_nsec = (long)(chunk % 1000) * 1000000L;
        nanosleep(&ts, NULL);
        lr_power_idle_tick();
        left -= chunk;
    }
}
