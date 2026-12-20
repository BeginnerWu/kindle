#include "image.h"

/* Only the formats a book actually ships: JPEG covers, PNG/GIF illustrations
 * and the odd BMP. HDR, PSD, TGA, PIC and PNM are compiled out; every one of
 * them would be dead code in the binary. stdio is not needed either, since
 * bytes always arrive in memory (network response or cache file). */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_PNM
#define STBI_NO_PIC
#include "stb_image.h"

/* A 512 MB Kindle cannot afford a 40 MP photo: 4 bytes per pixel at decode
 * time is already 160 MB. Real covers are 200x300 and illustrations a few
 * megapixels, so anything past this is a mistake, not a page. */
#define LR_IMAGE_MAX_PIXELS (16LL * 1000LL * 1000LL)

static unsigned char luma(unsigned r, unsigned g, unsigned b)
{
    return (unsigned char)((r * 299u + g * 587u + b * 114u + 500u) / 1000u);
}

/* Box filter downscale: each destination pixel is the mean of the source
 * rectangle it covers. Area averaging is what keeps a 1000 px illustration
 * from turning into noise at 960 px, and it is O(source) either way. */
static void scale_bounds(int sn, int dn, int *lo, int *hi)
{
    int i;

    for (i = 0; i < dn; i++) {
        int a = (int)((long long)i * sn / dn);
        int b = (int)((long long)(i + 1) * sn / dn);

        if (b <= a) {
            b = a + 1;
        }
        lo[i] = a;
        hi[i] = b;
    }
}

static unsigned char *resize_plane(const unsigned char *src, int sw, int sh,
                                   int dw, int dh)
{
    unsigned char *dst = lr_xmalloc((size_t)dw * (size_t)dh);
    int *sx0 = lr_xmalloc((size_t)dw * sizeof(int));
    int *sx1 = lr_xmalloc((size_t)dw * sizeof(int));
    int *sy0 = lr_xmalloc((size_t)dh * sizeof(int));
    int *sy1 = lr_xmalloc((size_t)dh * sizeof(int));
    int y;

    scale_bounds(sw, dw, sx0, sx1);
    scale_bounds(sh, dh, sy0, sy1);
    for (y = 0; y < dh; y++) {
        int ys = sy0[y];
        int ye = sy1[y];
        unsigned char *drow = dst + (size_t)y * (size_t)dw;
        int x;

        for (x = 0; x < dw; x++) {
            int xs = sx0[x];
            int xe = sx1[x];
            unsigned long sum = 0;
            int cnt = (ye - ys) * (xe - xs);
            int yy;
            int xx;

            for (yy = ys; yy < ye; yy++) {
                const unsigned char *row = src + (size_t)yy * (size_t)sw;

                for (xx = xs; xx < xe; xx++) {
                    sum += row[xx];
                }
            }
            drow[x] = (unsigned char)((sum + (unsigned long)cnt / 2) /
                                      (unsigned long)cnt);
        }
    }
    free(sx0);
    free(sx1);
    free(sy0);
    free(sy1);
    return dst;
}

int lr_image_decode(const unsigned char *data, size_t len, int max_w,
                    int max_h, lr_image *out)
{
    int w = 0;
    int h = 0;
    int n = 0;
    int req;
    int dw;
    int dh;
    int i;
    unsigned char *src;
    unsigned char *px;
    unsigned char *alpha = NULL;
    int has_alpha = 0;

    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (!data || len == 0 || len > 0x7fffffffUL) {
        return -1;
    }
    if (max_w < 8) {
        max_w = 8;
    }
    if (max_h < 8) {
        max_h = 8;
    }

    if (!stbi_info_from_memory(data, (int)len, &w, &h, &n)) {
        lr_log("image: not a known format (%lu bytes)", (unsigned long)len);
        return -1;
    }
    if (w <= 0 || h <= 0) {
        return -1;
    }
    if ((long long)w * (long long)h > LR_IMAGE_MAX_PIXELS) {
        lr_log("image: refusing %dx%d, too large for the device", w, h);
        return -1;
    }

    /* Grey for opaque files, RGBA only when the format actually has an alpha
     * channel: a JPEG then costs one byte per pixel instead of four. */
    req = (n == 2 || n == 4) ? 4 : 1;
    src = stbi_load_from_memory(data, (int)len, &w, &h, &n, req);
    if (!src) {
        lr_log("image: decode failed: %s", stbi_failure_reason());
        return -1;
    }

    px = lr_xmalloc((size_t)w * (size_t)h);
    if (req == 4) {
        alpha = lr_xmalloc((size_t)w * (size_t)h);
        for (i = 0; i < w * h; i++) {
            unsigned a = src[(size_t)i * 4 + 3];

            px[i] = luma(src[(size_t)i * 4], src[(size_t)i * 4 + 1],
                         src[(size_t)i * 4 + 2]);
            alpha[i] = (unsigned char)a;
            if (a != 255) {
                has_alpha = 1;
            }
        }
    } else {
        memcpy(px, src, (size_t)w * (size_t)h);
    }
    stbi_image_free(src);

    if (!has_alpha) {
        free(alpha);
        alpha = NULL;
    }

    dw = w;
    dh = h;
    if (w > max_w || h > max_h) {
        double sx = (double)max_w / (double)w;
        double sy = (double)max_h / (double)h;
        double s = sx < sy ? sx : sy;

        dw = (int)((double)w * s + 0.5);
        dh = (int)((double)h * s + 0.5);
        if (dw < 1) {
            dw = 1;
        }
        if (dh < 1) {
            dh = 1;
        }
    }
    if (dw != w || dh != h) {
        unsigned char *scaled = resize_plane(px, w, h, dw, dh);

        free(px);
        px = scaled;
        if (alpha) {
            unsigned char *sa = resize_plane(alpha, w, h, dw, dh);

            free(alpha);
            alpha = sa;
        }
        w = dw;
        h = dh;
    }

    out->w = w;
    out->h = h;
    out->px = px;
    out->alpha = alpha;
    return 0;
}

void lr_image_free(lr_image *img)
{
    if (!img) {
        return;
    }
    free(img->px);
    free(img->alpha);
    memset(img, 0, sizeof(*img));
}

int lr_image_fit_height(const lr_image *img, int width, int max_h)
{
    int h;

    if (!img || !img->px || img->w <= 0 || width <= 0) {
        return 0;
    }
    h = (int)((long long)img->h * width / img->w);
    if (h < 1) {
        h = 1;
    }
    if (max_h > 0 && h > max_h) {
        h = max_h;
    }
    return h;
}

void lr_image_draw_fit(lr_canvas *c, const lr_image *img, int x, int y,
                       int width, int max_h)
{
    int dw;
    int dh;
    int dx;
    int row;

    if (!c || !img || !img->px || img->w <= 0 || img->h <= 0) {
        return;
    }
    if (width < 1 || max_h < 1) {
        return;
    }

    dw = width;
    dh = (int)((long long)img->h * width / img->w);
    if (dh < 1) {
        dh = 1;
    }
    if (dh > max_h) {
        /* Too tall for the column: shrink both sides so it still fits. */
        dh = max_h;
        dw = (int)((long long)img->w * dh / img->h);
        if (dw > width) {
            dw = width;
        }
        if (dw < 1) {
            dw = 1;
        }
    }
    dx = x + (width - dw) / 2;

    /* The common thumbnail path draws the decoded bitmap at exactly the size
     * it was decoded to: copy rows instead of running the box filter with a
     * 1x1 source footprint and a division per byte. */
    if (dw == img->w && dh == img->h) {
        int col0;
        int col1;

        if (dx < 0) {
            col0 = -dx;
        } else {
            col0 = 0;
        }
        if (dx + dw > c->w) {
            col1 = c->w - dx;
        } else {
            col1 = dw;
        }
        if (col0 < col1) {
            for (row = 0; row < dh; row++) {
                int dy = y + row;
                const unsigned char *srow;
                unsigned char *dst;

                if (dy < 0 || dy >= c->h) {
                    continue;
                }
                srow = img->px + (size_t)row * (size_t)img->w;
                dst = c->px + (size_t)dy * (size_t)c->w + dx;
                if (!img->alpha) {
                    memcpy(dst + col0, srow + col0,
                           (size_t)(col1 - col0));
                } else {
                    const unsigned char *arow =
                        img->alpha + (size_t)row * (size_t)img->w;
                    int col;

                    for (col = col0; col < col1; col++) {
                        unsigned a = arow[col];

                        if (a == 0) {
                            continue;
                        }
                        if (a >= 255) {
                            dst[col] = srow[col];
                        } else {
                            dst[col] = (unsigned char)(
                                ((unsigned)srow[col] * a +
                                 (unsigned)dst[col] * (255u - a)) / 255u);
                        }
                    }
                }
            }
            return;
        }
    }

    /* Precompute the exact source footprint of every destination column and
     * row once, so the scaling loops never divide per pixel. When both axes
     * grow, each footprint is one source pixel: a direct nearest-neighbour
     * draw is byte-identical to the box filter. */
    if (dw >= img->w && dh >= img->h) {
        int *sx = lr_xmalloc((size_t)dw * sizeof(int));
        int *sy = lr_xmalloc((size_t)dh * sizeof(int));
        int col;

        for (col = 0; col < dw; col++) {
            sx[col] = (int)((long long)col * img->w / dw);
        }
        for (row = 0; row < dh; row++) {
            sy[row] = (int)((long long)row * img->h / dh);
        }
        for (row = 0; row < dh; row++) {
            int dy = y + row;
            const unsigned char *srow;
            unsigned char *dst;

            if (dy < 0 || dy >= c->h) {
                continue;
            }
            srow = img->px + (size_t)sy[row] * (size_t)img->w;
            dst = c->px + (size_t)dy * (size_t)c->w;
            if (!img->alpha) {
                for (col = 0; col < dw; col++) {
                    int px = dx + col;

                    if (px >= 0 && px < c->w) {
                        dst[px] = srow[sx[col]];
                    }
                }
            } else {
                const unsigned char *arow =
                    img->alpha + (size_t)sy[row] * (size_t)img->w;

                for (col = 0; col < dw; col++) {
                    int px = dx + col;
                    unsigned g;
                    unsigned a;

                    if (px < 0 || px >= c->w) {
                        continue;
                    }
                    g = srow[sx[col]];
                    a = arow[sx[col]];
                    if (a == 0) {
                        continue;
                    }
                    if (a >= 255) {
                        dst[px] = (unsigned char)g;
                    } else {
                        dst[px] = (unsigned char)((g * a +
                                                   dst[px] * (255u - a)) /
                                                  255u);
                    }
                }
            }
        }
        free(sx);
        free(sy);
        return;
    }

    {
        int *sx0 = lr_xmalloc((size_t)dw * sizeof(int));
        int *sx1 = lr_xmalloc((size_t)dw * sizeof(int));
        int *sy0 = lr_xmalloc((size_t)dh * sizeof(int));
        int *sy1 = lr_xmalloc((size_t)dh * sizeof(int));
        int col;

        scale_bounds(img->w, dw, sx0, sx1);
        scale_bounds(img->h, dh, sy0, sy1);
        for (row = 0; row < dh; row++) {
            int dy = y + row;
            unsigned char *dst;
            int ys;
            int ye;

            if (dy < 0 || dy >= c->h) {
                continue;
            }
            ys = sy0[row];
            ye = sy1[row];
            dst = c->px + (size_t)dy * (size_t)c->w;

            for (col = 0; col < dw; col++) {
                int px = dx + col;
                int xs;
                int xe;
                unsigned long sum = 0;
                unsigned long asum = 0;
                int cnt;
                int sx;
                int sy;
                unsigned g;
                unsigned a;

                if (px < 0 || px >= c->w) {
                    continue;
                }
                xs = sx0[col];
                xe = sx1[col];
                cnt = (ye - ys) * (xe - xs);
                for (sy = ys; sy < ye; sy++) {
                    const unsigned char *srow =
                        img->px + (size_t)sy * (size_t)img->w;
                    const unsigned char *arow =
                        img->alpha ? img->alpha + (size_t)sy * (size_t)img->w
                                   : NULL;

                    for (sx = xs; sx < xe; sx++) {
                        sum += srow[sx];
                        if (arow) {
                            asum += arow[sx];
                        }
                    }
                }
                g = (unsigned)((sum + (unsigned long)cnt / 2) /
                               (unsigned long)cnt);
                if (img->alpha) {
                    a = (unsigned)((asum + (unsigned long)cnt / 2) /
                                   (unsigned long)cnt);
                    if (a == 0) {
                        continue;
                    }
                    if (a >= 255) {
                        dst[px] = (unsigned char)g;
                    } else {
                        dst[px] = (unsigned char)((g * a +
                                                   dst[px] * (255u - a)) /
                                                  255u);
                    }
                } else {
                    dst[px] = (unsigned char)g;
                }
            }
        }
        free(sx0);
        free(sx1);
        free(sy0);
        free(sy1);
    }
}
