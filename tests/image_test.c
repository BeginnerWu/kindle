/*
 * image_test.c — decode and scale without a device.
 *
 * The cover/illustration path is the one place where a malformed byte can eat
 * the reader's memory, so the decoder is tested against hand-built BMPs with
 * known pixel values, a downscale that has to average, and plain junk.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image.h"

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static void put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

/* Header for a 24bpp bottom-up BMP of w x h; returns the pixel offset and
 * leaves the pixel rows to the caller. */
static size_t bmp_head(unsigned char *bmp, int w, int h, int *row)
{
    size_t off = 54;
    int stride = (w * 3 + 3) & ~3;

    *row = stride;
    memset(bmp, 0, off + (size_t)stride * (size_t)h);
    bmp[0] = 'B';
    bmp[1] = 'M';
    put32(bmp + 2, (unsigned long)(off + (size_t)stride * (size_t)h));
    put32(bmp + 10, (unsigned long)off);
    put32(bmp + 14, 40);
    put32(bmp + 18, (unsigned long)w);
    put32(bmp + 22, (unsigned long)h);
    put16(bmp + 26, 1);
    put16(bmp + 28, 24);
    put32(bmp + 34, (unsigned long)(stride * h));
    return off;
}

static void bmp_put(unsigned char *row, int x, unsigned char r, unsigned char g,
                    unsigned char b)
{
    row[x * 3] = b; /* BGR */
    row[x * 3 + 1] = g;
    row[x * 3 + 2] = r;
}

/* 4x2, 24 bpp, bottom-up (as BMP stores it):
 *   top    row: black white red   red
 *   bottom row: white black red   red
 * The red block is here to check the luma weights, not just the average. */
static size_t make_bmp(unsigned char *bmp)
{
    const int w = 4;
    const int h = 2;
    int stride;
    size_t off = bmp_head(bmp, w, h, &stride);
    int y;

    for (y = 0; y < h; y++) {
        unsigned char *p = bmp + off + (size_t)y * (size_t)stride;
        int top = (y == h - 1); /* BMP stores the top row last */
        int x;

        for (x = 0; x < w; x++) {
            unsigned char r = 255;
            unsigned char g = 255;
            unsigned char b = 255;

            if (x >= 2) {
                r = 255;
                g = 0;
                b = 0;
            } else if ((x == 0) == top) {
                r = g = b = 0;
            }
            bmp_put(p, x, r, g, b);
        }
    }
    return off + (size_t)stride * (size_t)h;
}

/* 16x16 checkerboard of pure black and white. Every 2x2 block, and therefore
 * every halved destination pixel, averages to exactly 128. */
static size_t make_checker(unsigned char *bmp)
{
    const int w = 16;
    const int h = 16;
    int stride;
    size_t off = bmp_head(bmp, w, h, &stride);
    int y;

    for (y = 0; y < h; y++) {
        unsigned char *p = bmp + off + (size_t)y * (size_t)stride;
        int x;

        for (x = 0; x < w; x++) {
            unsigned char v = ((x + y) & 1) ? 255 : 0;

            bmp_put(p, x, v, v, v);
        }
    }
    return off + (size_t)stride * (size_t)h;
}

int main(void)
{
    unsigned char bmp[4096];
    size_t len = make_bmp(bmp);
    lr_image img;
    const unsigned char junk[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05};

    /* 1) decode at native size */
    check(lr_image_decode(bmp, len, 100, 100, &img) == 0, "decode bmp");
    check(img.w == 4 && img.h == 2, "native size");
    if (img.w == 4 && img.h == 2) {
        check(img.px[0] == 0, "top-left black");
        check(img.px[1] == 255, "top white");
        check(img.px[2] == 76, "red luma");
        check(img.px[4] == 255, "bottom-left white");
        check(img.px[5] == 0, "bottom black");
        check(lr_image_fit_height(&img, 8, 100) == 4,
              "fit height keeps ratio");
        check(lr_image_fit_height(&img, 8, 2) == 2, "fit height respects cap");
        check(lr_image_fit_height(&img, 0, 100) == 0, "fit height of 0 width");
    }
    check(img.alpha == NULL, "bmp has no alpha");
    lr_image_free(&img);
    check(img.px == NULL && img.w == 0, "free clears");
    check(lr_image_fit_height(&img, 8, 100) == 0, "fit height after free");

    /* 2) halve a checkerboard: each pixel is the mean of a 2x2 block */
    len = make_checker(bmp);
    check(lr_image_decode(bmp, len, 8, 8, &img) == 0, "decode scaled");
    check(img.w == 8 && img.h == 8, "scaled size");
    if (img.w == 8 && img.h == 8) {
        int i;
        int all = 1;

        for (i = 0; i < 64; i++) {
            if (img.px[i] != 128) {
                all = 0;
            }
        }
        check(all, "checker blocks average to 128");
    }
    lr_image_free(&img);

    /* 3) never upscale: a 16x16 image asked for 40x40 stays 16x16 */
    check(lr_image_decode(bmp, len, 40, 40, &img) == 0, "decode small");
    check(img.w == 16 && img.h == 16, "no upscale");
    lr_image_free(&img);

    /* 4) junk and empty input fail without touching the output */
    check(lr_image_decode(junk, sizeof(junk), 100, 100, &img) != 0,
          "junk rejected");
    check(img.px == NULL, "junk leaves no pixels");
    check(lr_image_decode(NULL, 0, 100, 100, &img) != 0, "empty rejected");
    check(lr_image_decode(bmp, len, 100, 100, NULL) != 0, "NULL out rejected");

    if (failures) {
        printf("image_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("image_test: ok\n");
    return 0;
}
