#include "ui.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

int lr_shelf_px_for(int font_px)
{
    int px = font_px * 3 / 4;

    if (px < 20) {
        px = 20;
    }
    if (px > 48) {
        px = 48;
    }
    return px;
}

int lr_shelf_small_px_for(int shelf_px)
{
    int px = shelf_px * 2 / 3;

    if (px < 18) {
        px = 18;
    }
    if (px > 36) {
        px = 36;
    }
    return px;
}

void lr_canvas_init(lr_canvas *c, unsigned char *px, int w, int h)
{
    c->px = px;
    c->w = w;
    c->h = h;
    c->ink = 0;
    c->paper = 255;
}

static inline void fill_span(unsigned char *dst, int n, unsigned char v)
{
    int i = 0;

#if defined(__SSE2__)
    const __m128i vv = _mm_set1_epi8((char)v);

    for (; i + 64 <= n; i += 64) {
        _mm_storeu_si128((__m128i *)(void *)(dst + i), vv);
        _mm_storeu_si128((__m128i *)(void *)(dst + i + 16), vv);
        _mm_storeu_si128((__m128i *)(void *)(dst + i + 32), vv);
        _mm_storeu_si128((__m128i *)(void *)(dst + i + 48), vv);
    }
    for (; i + 16 <= n; i += 16) {
        _mm_storeu_si128((__m128i *)(void *)(dst + i), vv);
    }
#endif
    for (; i < n; i++) {
        dst[i] = v;
    }
}

void lr_canvas_clear(lr_canvas *c, unsigned char v)
{
    fill_span(c->px, c->w * c->h, v);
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
        fill_span(c->px + (size_t)(y + row) * (size_t)c->w + x0,
                  x1 - x0, v);
    }
}

void lr_canvas_hline(lr_canvas *c, int x, int y, int w, int thickness,
                     unsigned char v)
{
    lr_canvas_fill_rect(c, x, y, w, thickness, v);
}

/* A circle of radius r is reused across every icon and rounded corner, and
 * its 4x4 sub-pixel coverage pattern only depends on r. Cache the pattern
 * once per radius instead of re-testing 16 sample points per pixel on every
 * paint. LR_CC_MAX covers every radius in the UI; larger ones use the old
 * direct loop. */
#define LR_CC_MAX 48
#define LR_CC_STRIDE (2 * LR_CC_MAX + 1)
#define LR_CC_TOTAL ((LR_CC_MAX + 1) * \
                     (4 * LR_CC_MAX * LR_CC_MAX + 8 * LR_CC_MAX + 3) / 3)
static unsigned char g_cc_data[LR_CC_TOTAL];
static int g_cc_off[LR_CC_MAX + 1];
static unsigned char g_cc_ready[LR_CC_MAX + 1];
static int g_cc_inited;

static unsigned char *circle_coverage(int r)
{
    int w;
    int r2;
    int dy;

    if (r < 0 || r > LR_CC_MAX) {
        return NULL;
    }
    if (!g_cc_inited) {
        int off = 0;
        int i;

        for (i = 0; i <= LR_CC_MAX; i++) {
            int side = 2 * i + 1;

            g_cc_off[i] = off;
            off += side * side;
        }
        g_cc_inited = 1;
    }
    if (g_cc_ready[r]) {
        return g_cc_data + g_cc_off[r];
    }
    {
        unsigned char *cov = g_cc_data + g_cc_off[r];

        w = 2 * r + 1;
        r2 = 16 * r * r;
        for (dy = -r; dy <= r; dy++) {
            int dx;

            for (dx = -r; dx <= r; dx++) {
                int cover = 0;
                int sy;
                int sx;

                for (sy = 0; sy < 4; sy++) {
                    int dy4 = 4 * dy + 2 * sy + 1;

                    for (sx = 0; sx < 4; sx++) {
                        int dx4 = 4 * dx + 2 * sx + 1;

                        if (dx4 * dx4 + dy4 * dy4 <= r2) {
                            cover++;
                        }
                    }
                }
                cov[(dy + r) * w + dx + r] = (unsigned char)cover;
            }
        }
        g_cc_ready[r] = 1;
        return cov;
    }
}

void lr_canvas_fill_circle(lr_canvas *c, int cx, int cy, int r,
                           unsigned char v)
{
    int x;
    int y;
    int sx;
    int sy;
    int r2;
    unsigned char *cov;
    int w;

    if (r <= 0) {
        return;
    }
    cov = circle_coverage(r);
    if (cov) {
        int x0 = cx - r;
        int x1 = cx + r;
        int y0 = cy - r;
        int y1 = cy + r;

        if (x0 < 0) {
            x0 = 0;
        }
        if (x1 >= c->w) {
            x1 = c->w - 1;
        }
        if (y0 < 0) {
            y0 = 0;
        }
        if (y1 >= c->h) {
            y1 = c->h - 1;
        }
        if (x0 > x1 || y0 > y1) {
            return;
        }
        w = 2 * r + 1;
        for (y = y0; y <= y1; y++) {
            const unsigned char *crow =
                cov + (y - cy + r) * w + (x0 - cx + r);
            unsigned char *dst = c->px + (size_t)y * (size_t)c->w + x0;
            int n = x1 - x0 + 1;
            int i;

            for (i = 0; i < n; i++) {
                unsigned cover = crow[i];

                if (cover == 0) {
                    continue;
                }
                if (cover == 16) {
                    dst[i] = v;
                } else {
                    dst[i] = (unsigned char)(
                        (dst[i] * (16u - cover) + v * cover) / 16u);
                }
            }
        }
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

/* Precomputed exact blend tables for the handful of ink values the UI uses:
 * table[(dst << 8) | cover] == (dst * (255 - cover) + ink * cover) / 255.
 * A glyph is a small bitmap blended into the same canvas repeatedly, so one
 * byte load per covered pixel replaces two multiplies and the divide. */
#define LR_BLEND_SLOTS 8
static unsigned char g_blend[LR_BLEND_SLOTS][65536];
static unsigned char g_blend_ink[LR_BLEND_SLOTS];
static unsigned char g_blend_ready[LR_BLEND_SLOTS];
static int g_blend_next;

static const unsigned char *blend_table(unsigned ink)
{
    int i;
    int slot;
    unsigned dst;

    for (i = 0; i < LR_BLEND_SLOTS; i++) {
        if (g_blend_ready[i] && g_blend_ink[i] == ink) {
            return g_blend[i];
        }
    }
    slot = g_blend_next;
    g_blend_next = (g_blend_next + 1) % LR_BLEND_SLOTS;
    for (dst = 0; dst < 256; dst++) {
        unsigned char *row = g_blend[slot] + (dst << 8);
        unsigned base = dst * 255u;
        int step = (int)ink - (int)dst;
        unsigned cover;

        /* numerator = dst*(255-cover) + ink*cover: walks linearly. */
        for (cover = 0; cover < 256; cover++) {
            unsigned num = (unsigned)((int)base + step * (int)cover);

            row[cover] = (unsigned char)((num + 1u + (num >> 8)) >> 8);
        }
    }
    g_blend_ink[slot] = (unsigned char)ink;
    g_blend_ready[slot] = 1;
    return g_blend[slot];
}

#if defined(__SSE2__)
/* Eight 16-bit lanes of (dst*(255-cover) + ink*cover) / 255, rounded down
 * with the same exact 16-bit divide-by-255 sequence as blend_table. */
static inline __m128i blend_vec8(__m128i dst, __m128i cover, __m128i k255,
                                __m128i kink, __m128i one)
{
    __m128i inv = _mm_sub_epi16(k255, cover);
    __m128i num = _mm_add_epi16(_mm_mullo_epi16(dst, inv),
                                _mm_mullo_epi16(cover, kink));
    __m128i q = _mm_srli_epi16(num, 8);

    q = _mm_add_epi16(q, num);
    q = _mm_add_epi16(q, one);
    return _mm_srli_epi16(q, 8);
}
#endif

static int draw_glyph_adv(lr_canvas *c, lr_font *f, int pen_x, int baseline,
                          uint32_t cp)
{
    lr_bitmap bm;
    const unsigned char *tbl;
    int left;
    int top;
    int x0;
    int x1;
    int row0;
    int row1;
    int row;
    int adv;

    if (lr_font_bitmap(f, cp, &bm) != 0) {
        return lr_font_advance(f, cp);
    }
    adv = bm.advance;
    if (!bm.bm || bm.w <= 0 || bm.h <= 0) {
        return adv;
    }

    left = pen_x + bm.x0;
    top = baseline + bm.y0;
    x0 = 0;
    x1 = bm.w;
    row0 = 0;
    row1 = bm.h;
    if (left < 0) {
        x0 = -left;
    }
    if (left + bm.w > c->w) {
        x1 = c->w - left;
    }
    if (top < 0) {
        row0 = -top;
    }
    if (top + bm.h > c->h) {
        row1 = c->h - top;
    }
    if (x0 >= x1 || row0 >= row1) {
        return adv;
    }
    tbl = blend_table(c->ink);

#if defined(__SSE2__)
    {
        const __m128i zero = _mm_setzero_si128();
        const __m128i k255 = _mm_set1_epi16(255);
        const __m128i kink = _mm_set1_epi16((short)c->ink);
        const __m128i one = _mm_set1_epi16(1);

        for (row = row0; row < row1; row++) {
            const unsigned char *src =
                bm.bm + (size_t)row * (size_t)bm.w + x0;
            unsigned char *dst =
                c->px + (size_t)(top + row) * (size_t)c->w + left + x0;
            int n = x1 - x0;
            int col = 0;

            for (; col + 16 <= n; col += 16) {
                __m128i s = _mm_loadu_si128(
                    (const __m128i *)(const void *)(src + col));
                __m128i d = _mm_loadu_si128(
                    (const __m128i *)(const void *)(dst + col));
                __m128i slo = _mm_unpacklo_epi8(s, zero);
                __m128i shi = _mm_unpackhi_epi8(s, zero);
                __m128i dlo = _mm_unpacklo_epi8(d, zero);
                __m128i dhi = _mm_unpackhi_epi8(d, zero);
                __m128i rlo = blend_vec8(dlo, slo, k255, kink, one);
                __m128i rhi = blend_vec8(dhi, shi, k255, kink, one);

                _mm_storeu_si128((__m128i *)(void *)(dst + col),
                                 _mm_packus_epi16(rlo, rhi));
            }
            for (; col + 8 <= n; col += 8) {
                __m128i s = _mm_loadl_epi64(
                    (const __m128i *)(const void *)(src + col));
                __m128i d = _mm_loadl_epi64(
                    (const __m128i *)(const void *)(dst + col));
                __m128i slo = _mm_unpacklo_epi8(s, zero);
                __m128i dlo = _mm_unpacklo_epi8(d, zero);
                __m128i rlo = blend_vec8(dlo, slo, k255, kink, one);

                _mm_storel_epi64((__m128i *)(void *)(dst + col),
                                 _mm_packus_epi16(rlo, zero));
            }
            for (; col < n; col++) {
                unsigned px = dst[col];

                dst[col] = tbl[(px << 8) | src[col]];
            }
        }
    }
#else
    for (row = row0; row < row1; row++) {
        const unsigned char *src = bm.bm + (size_t)row * (size_t)bm.w + x0;
        unsigned char *dst =
            c->px + (size_t)(top + row) * (size_t)c->w + left + x0;
        int n = x1 - x0;
        int col = 0;

        /* cover == 0 maps dst to itself in the table, so the whole span can
         * run branchlessly and let the CPU overlap loads. */
        for (; col + 4 <= n; col += 4) {
            unsigned p0 = dst[col];
            unsigned p1 = dst[col + 1];
            unsigned p2 = dst[col + 2];
            unsigned p3 = dst[col + 3];

            dst[col] = tbl[(p0 << 8) | src[col]];
            dst[col + 1] = tbl[(p1 << 8) | src[col + 1]];
            dst[col + 2] = tbl[(p2 << 8) | src[col + 2]];
            dst[col + 3] = tbl[(p3 << 8) | src[col + 3]];
        }
        for (; col < n; col++) {
            unsigned px = dst[col];

            dst[col] = tbl[(px << 8) | src[col]];
        }
    }
#endif
    return adv;
}

void lr_draw_glyph(lr_canvas *c, lr_font *f, int pen_x, int baseline,
                   uint32_t cp)
{
    (void)draw_glyph_adv(c, f, pen_x, baseline, cp);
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

    /* Pass 1: measure, and count the gaps that may absorb slack. Without a
     * target width there is no slack to distribute, so draw in one pass. */
    if (target_w > 0) {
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

        adv = draw_glyph_adv(c, f, pen, baseline, cp);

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
