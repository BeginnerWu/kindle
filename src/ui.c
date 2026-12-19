#include "ui.h"

void lr_canvas_init(lr_canvas *c, unsigned char *px, int w, int h)
{
    c->px = px;
    c->w = w;
    c->h = h;
    c->ink = 0;
    c->paper = 255;
}

void lr_canvas_clear(lr_canvas *c, unsigned char v)
{
    memset(c->px, v, (size_t)c->w * (size_t)c->h);
    c->paper = v;
}

void lr_canvas_set_ink(lr_canvas *c, unsigned char ink)
{
    c->ink = ink;
}

void lr_canvas_fill_rect(lr_canvas *c, int x, int y, int w, int h,
                         unsigned char v)
{
    int row;
    int x0 = x;
    int x1 = x + w;

    if (x0 < 0) {
        x0 = 0;
    }
    if (x1 > c->w) {
        x1 = c->w;
    }
    if (x0 >= x1) {
        return;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (h <= 0 || y >= c->h) {
        return;
    }
    if (y + h > c->h) {
        h = c->h - y;
    }

    for (row = 0; row < h; row++) {
        memset(c->px + (size_t)(y + row) * (size_t)c->w + x0, v,
               (size_t)(x1 - x0));
    }
}

void lr_canvas_hline(lr_canvas *c, int x, int y, int w, int thickness,
                     unsigned char v)
{
    lr_canvas_fill_rect(c, x, y, w, thickness, v);
}

void lr_canvas_fill_circle(lr_canvas *c, int cx, int cy, int r,
                           unsigned char v)
{
    int x;
    int y;
    int sx;
    int sy;
    int r2;

    if (r <= 0) {
        return;
    }
    r2 = 16 * r * r;
    for (y = cy - r; y <= cy + r; y++) {
        if (y < 0 || y >= c->h) {
            continue;
        }
        for (x = cx - r; x <= cx + r; x++) {
            int cover = 0;
            int dx4;
            int dy4;

            if (x < 0 || x >= c->w) {
                continue;
            }
            /* 4x4 sub-pixel samples, measured in quarter pixels. */
            for (sy = 0; sy < 4; sy++) {
                dy4 = 4 * (y - cy) + 2 * sy + 1;
                for (sx = 0; sx < 4; sx++) {
                    dx4 = 4 * (x - cx) + 2 * sx + 1;
                    if (dx4 * dx4 + dy4 * dy4 <= r2) {
                        cover++;
                    }
                }
            }
            if (cover) {
                unsigned char *p = c->px + (size_t)y * (size_t)c->w + x;

                *p = (unsigned char)((*p * (16 - cover) + v * cover) / 16);
            }
        }
    }
}

int lr_measure(lr_font *f, const char *s, size_t start, size_t end)
{
    size_t i = start;
    int total = 0;

    while (i < end) {
        uint32_t cp;

        if (!lr_utf8_next(s, end, &i, &cp)) {
            break;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        total += lr_font_advance(f, cp);
    }
    return total;
}

void lr_draw_glyph(lr_canvas *c, lr_font *f, int pen_x, int baseline,
                   uint32_t cp)
{
    lr_bitmap bm;
    int left;
    int top;
    int row;

    if (lr_font_bitmap(f, cp, &bm) != 0 || !bm.bm || bm.w <= 0 || bm.h <= 0) {
        return;
    }

    left = pen_x + bm.x0;
    top = baseline + bm.y0;

    for (row = 0; row < bm.h; row++) {
        const unsigned char *src;
        unsigned char *dst;
        int y = top + row;
        int col;

        if (y < 0 || y >= c->h) {
            continue;
        }
        src = bm.bm + (size_t)row * (size_t)bm.w;
        dst = c->px + (size_t)y * (size_t)c->w;

        for (col = 0; col < bm.w; col++) {
            unsigned cover = src[col];
            int x = left + col;

            if (cover == 0 || x < 0 || x >= c->w) {
                continue;
            }
            /* Blend the glyph's coverage from whatever is under it to the
             * canvas ink: black on white for the shelf, theme ink on paper
             * for the reader (night mode blends white-ish ink, not black). */
            {
                unsigned dstv = dst[x];
                unsigned inkv = c->ink;

                dst[x] = (unsigned char)((dstv * (255u - cover) +
                                          inkv * cover) / 255u);
            }
        }
    }
}

/* Justification cap: never stretch a gap past half an em, or CJK text with
 * full-width spaces starts to look like a table. */
static int gap_cap(const lr_font *f)
{
    int cap = lr_font_px(f) / 2;

    return cap < 1 ? 1 : cap;
}

int lr_draw_run(lr_canvas *c, lr_font *f, int x, int baseline, const char *s,
                size_t start, size_t end, int target_w)
{
    size_t i = start;
    int n = 0;
    int spaces = 0;
    int natural = 0;
    int extra = 0;
    int bonus = 0;
    int bonus_left = 0;
    int pen = x;

    /* Pass 1: measure, and count the gaps that may absorb slack. */
    while (i < end) {
        uint32_t cp;

        if (!lr_utf8_next(s, end, &i, &cp)) {
            break;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        natural += lr_font_advance(f, cp);
        if (cp == ' ') {
            spaces++;
        }
        n++;
    }

    if (target_w > 0 && n > 1 && natural < target_w) {
        extra = target_w - natural;
        if (spaces > 0) {
            bonus = extra / spaces;
            if (bonus > gap_cap(f)) {
                bonus = gap_cap(f);
            }
            bonus_left = 0;
        } else {
            bonus = extra / (n - 1);
            if (bonus > gap_cap(f)) {
                bonus = gap_cap(f);
            }
            bonus_left = extra - bonus * (n - 1);
        }
    }

    /* Pass 2: draw, inserting the slack. */
    i = start;
    while (i < end) {
        uint32_t cp;
        int adv;

        if (!lr_utf8_next(s, end, &i, &cp)) {
            break;
        }
        if (cp == '\t') {
            cp = ' ';
        }

        lr_draw_glyph(c, f, pen, baseline, cp);
        adv = lr_font_advance(f, cp);

        if (extra > 0) {
            if (spaces > 0) {
                if (cp == ' ') {
                    adv += bonus;
                }
            } else {
                adv += bonus;
                if (bonus_left > 0) {
                    adv += 1;
                    bonus_left--;
                }
            }
        }
        pen += adv;
    }

    return pen - x;
}

int lr_draw_text(lr_canvas *c, lr_font *f, int x, int baseline, const char *s)
{
    return lr_draw_run(c, f, x, baseline, s, 0, strlen(s), 0);
}

int lr_draw_text_right(lr_canvas *c, lr_font *f, int right, int baseline,
                       const char *s)
{
    int w = lr_measure(f, s, 0, strlen(s));

    return lr_draw_text(c, f, right - w, baseline, s);
}

int lr_draw_text_center(lr_canvas *c, lr_font *f, int cx, int baseline,
                        const char *s)
{
    int w = lr_measure(f, s, 0, strlen(s));

    return lr_draw_text(c, f, cx - w / 2, baseline, s);
}

int lr_fit_prefix(lr_font *f, int maxw, const char *s, size_t *bytes, int *cut)
{
    size_t n = strlen(s);
    size_t i = 0;
    size_t fit = 0;
    int w = 0;
    int ell;
    int full;

    *bytes = 0;
    *cut = 0;
    full = lr_measure(f, s, 0, n);
    if (full <= maxw) {
        *bytes = n;
        return full;
    }

    ell = lr_font_advance(f, 0x2026);
    while (i < n) {
        uint32_t cp;
        int adv;

        if (!lr_utf8_next(s, n, &i, &cp)) {
            break;
        }
        adv = lr_font_advance(f, cp);
        if (w + adv + ell > maxw) {
            break;
        }
        w += adv;
        fit = i;
    }
    *cut = 1;
    *bytes = fit;
    return w;
}

void lr_draw_fit(lr_canvas *c, lr_font *f, int x, int baseline, int maxw,
                 const char *s)
{
    size_t fit;
    int cut;
    int w = lr_fit_prefix(f, maxw, s, &fit, &cut);

    if (s[0] && fit > 0) {
        lr_draw_run(c, f, x, baseline, s, 0, fit, 0);
    }
    if (cut) {
        lr_draw_glyph(c, f, x + w, baseline, 0x2026);
    }
}

void lr_draw_fit_right(lr_canvas *c, lr_font *f, int right, int baseline,
                       int maxw, const char *s)
{
    size_t fit;
    int cut;
    int w = lr_fit_prefix(f, maxw, s, &fit, &cut);
    int total = w + (cut ? lr_font_advance(f, 0x2026) : 0);

    lr_draw_fit(c, f, right - total, baseline, maxw, s);
}

void lr_draw_fit_center(lr_canvas *c, lr_font *f, int cx, int baseline,
                        int maxw, const char *s)
{
    size_t fit;
    int cut;
    int w = lr_fit_prefix(f, maxw, s, &fit, &cut);
    int total = w + (cut ? lr_font_advance(f, 0x2026) : 0);

    lr_draw_fit(c, f, cx - total / 2, baseline, maxw, s);
}
