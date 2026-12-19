/* Host test for the built-in PDF parser/renderer. Builds a small PDF in
 * memory (classic xref, shapes, an image and optionally a Flate content
 * stream) and checks the rendered pixels. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pdf.h"

/* Minimal canvas helpers (ui.c is not linked into this test). */
void lr_canvas_init(lr_canvas *c, unsigned char *px, int w, int h)
{
    c->px = px;
    c->w = w;
    c->h = h;
    c->ink = 0;
    c->paper = 255;
}

void lr_canvas_set_ink(lr_canvas *c, unsigned char ink)
{
    c->ink = ink;
}

void lr_canvas_clear(lr_canvas *c, unsigned char v)
{
    memset(c->px, v, (size_t)c->w * (size_t)c->h);
}

static int failures = 0;

static void expect(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static void put(lr_buf *b, const char *s)
{
    lr_buf_adds(b, s);
}

static void build_pdf_pad(lr_buf *b, int flate, size_t pad)
{
    static const unsigned char zcontent[] = {
        0x78, 0x9c, 0x33, 0x50, 0x48, 0x57, 0x30, 0x34, 0x00, 0x21, 0x53, 0x03,
        0x05, 0x63, 0x03, 0x85, 0xa2, 0x54, 0x85, 0x34, 0x2e, 0x00, 0x2d, 0x07,
        0x04, 0x48
    };
    static const unsigned char image[4] = {0, 128, 255, 64};
    const char *content;
    char obj[1024];
    long offs[8];
    int i;

    put(b, "%PDF-1.4\n");
    while (pad > 0) {
        static char spaces[4096];
        size_t chunk = pad > sizeof(spaces) ? sizeof(spaces) : pad;

        if (!spaces[0]) {
            memset(spaces, ' ', sizeof(spaces));
        }
        lr_buf_add(b, spaces, chunk);
        pad -= chunk;
    }
    offs[1] = (long)b->len;
    put(b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offs[2] = (long)b->len;
    put(b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 "
           "/MediaBox [0 0 200 100] >>\nendobj\n");
    offs[3] = (long)b->len;
    put(b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Resources "
           "<< /Font << /F1 5 0 R >> /XObject << /Im1 6 0 R >> >> "
           "/Contents 4 0 R >>\nendobj\n");
    offs[4] = (long)b->len;
    if (flate) {
        snprintf(obj, sizeof(obj),
                 "4 0 obj\n<< /Filter /FlateDecode /Length %lu >>\nstream\n",
                 (unsigned long)sizeof(zcontent));
        put(b, obj);
        lr_buf_add(b, zcontent, sizeof(zcontent));
        put(b, "\nendstream\nendobj\n");
    } else {
        content = "0 g q 1 0 0 1 20 60 cm 0 0 80 20 re f Q\n"
                  "q 50 0 0 20 120 50 cm /Im1 Do Q\n"
                  "BT /F1 24 Tf 1 0 0 1 20 30 Tm (Hi) Tj ET\n";
        snprintf(obj, sizeof(obj),
                 "4 0 obj\n<< /Length %lu >>\nstream\n", 
                 (unsigned long)strlen(content));
        put(b, obj);
        put(b, content);
        put(b, "endstream\nendobj\n");
    }
    offs[5] = (long)b->len;
    put(b, "5 0 obj\n<< /Type /Font /Subtype /Type1 "
           "/BaseFont /Helvetica >>\nendobj\n");
    offs[6] = (long)b->len;
    snprintf(obj, sizeof(obj),
             "6 0 obj\n<< /Type /XObject /Subtype /Image /Width 2 "
             "/Height 2 /ColorSpace /DeviceGray /BitsPerComponent 8 "
             "/Length %lu >>\nstream\n",
             (unsigned long)sizeof(image));
    put(b, obj);
    lr_buf_add(b, image, sizeof(image));
    put(b, "\nendstream\nendobj\n");
    {
        long xref = (long)b->len;

        snprintf(obj, sizeof(obj), "xref\n0 7\n0000000000 65535 f \n");
        put(b, obj);
        for (i = 1; i <= 6; i++) {
            snprintf(obj, sizeof(obj), "%010ld 00000 n \n", offs[i]);
            put(b, obj);
        }
        snprintf(obj, sizeof(obj),
                 "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n",
                 xref);
        put(b, obj);
    }
}

static void build_pdf(lr_buf *b, int flate)
{
    build_pdf_pad(b, flate, 0);
}

static unsigned char px(const unsigned char *buf, int w, int x, int y)
{
    return buf[(size_t)y * (size_t)w + (size_t)x];
}

int main(int argc, char **argv)
{
    lr_buf b;
    lr_pdf *p;
    char err[200];
    unsigned char img[200 * 100];
    lr_canvas cv;
    const char *font_path = argc > 1 ? argv[1] : NULL;

    /* ---- basic shapes + image ---------------------------------------- */
    lr_buf_init(&b);
    build_pdf(&b, 0);
    p = lr_pdf_open_mem((const unsigned char *)b.p, b.len, err, sizeof(err));
    expect(p != NULL, "open simple PDF");
    if (!p) {
        fprintf(stderr, "open: %s\n", err);
        return 1;
    }
    if (font_path) {
        lr_pdf_set_fallback_font(p, font_path);
    }
    expect(lr_pdf_page_count(p) == 1, "one page");
    {
        float vw = 0;
        float vh = 0;
        int rot = 0;

        expect(lr_pdf_page_info(p, 0, &vw, &vh, &rot) == 0, "page info");
        expect(fabsf(vw - 200.0f) < 0.01f && fabsf(vh - 100.0f) < 0.01f,
               "page size 200x100");
        expect(rot == 0, "rotation 0");
    }
    memset(img, 0x55, sizeof(img));
    lr_canvas_init(&cv, img, 200, 100);
    expect(lr_pdf_render_page(p, 0, &cv, 255, 0, 1.0f, 0.0f, 0.0f) == 0,
           "render page");
    /* Rectangle PDF (20,60)-(100,80) -> device x 20..100, y 20..40. */
    expect(px(img, 200, 50, 30) < 30, "filled rect is dark");
    expect(px(img, 200, 10, 30) > 240, "outside rect is paper");
    expect(px(img, 200, 150, 80) > 240, "bottom area is paper");
    /* Image square at PDF (120,50)-(170,70): device x 120..170, y 30..50. */
    expect(px(img, 200, 125, 35) < 40, "image top-left black");
    expect(px(img, 200, 160, 35) > 90 && px(img, 200, 160, 35) < 170,
           "image top-right mid gray");
    expect(px(img, 200, 125, 45) > 220, "image bottom-left white");
    expect(px(img, 200, 160, 45) < 110, "image bottom-right dark gray");
    if (font_path) {
        int x;
        int y;
        int dark = 0;

        /* Text "Hi" at PDF (20,30), 24 pt -> device x ~20..70, y ~45..75. */
        for (y = 40; y < 80; y++) {
            for (x = 16; x < 90; x++) {
                if (px(img, 200, x, y) < 128) {
                    dark++;
                }
            }
        }
        expect(dark > 20, "fallback text renders visible glyphs");
    }
    lr_pdf_close(p);
    lr_buf_free(&b);

    /* ---- Flate-compressed content stream ----------------------------- */
    lr_buf_init(&b);
    build_pdf(&b, 1);
    p = lr_pdf_open_mem((const unsigned char *)b.p, b.len, err, sizeof(err));
    expect(p != NULL, "open Flate PDF");
    if (p) {
        memset(img, 0x55, sizeof(img));
        lr_canvas_init(&cv, img, 200, 100);
        expect(lr_pdf_render_page(p, 0, &cv, 255, 0, 1.0f, 0.0f, 0.0f) == 0,
               "render Flate page");
        /* PDF rect (10,10)-(60,40) -> device x 10..60, y 60..90. */
        expect(px(img, 200, 30, 70) < 30, "Flate rect dark");
        expect(px(img, 200, 70, 70) > 240, "Flate rect outside paper");
        lr_pdf_close(p);
    }
    lr_buf_free(&b);

    /* ---- invalid and encrypted-looking inputs ------------------------ */
    p = lr_pdf_open_mem((const unsigned char *)"hello", 5, err, sizeof(err));
    expect(p == NULL, "reject non-PDF");

    /* ---- page rotation reporting and rotated rendering --------------- */
    {
        const char *s =
            "%PDF-1.4\n"
            "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n"
            "3 0 obj\n<< /Type /Page /Parent 2 0 R /Rotate 90 "
            "/MediaBox [0 0 300 400] /Contents 4 0 R >>\nendobj\n"
            "4 0 obj\n<< /Length 21 >>\nstream\n"
            "0 g 0 0 100 50 re f\n\nendstream\nendobj\n"
            "trailer\n<< /Root 1 0 R >>\n%%EOF\n";

        p = lr_pdf_open_mem((const unsigned char *)s, strlen(s), err,
                            sizeof(err));
        expect(p != NULL, "open xref-less rotated PDF (scan fallback)");
        if (p) {
            float vw = 0;
            float vh = 0;
            int rot = 0;
            unsigned char rbuf[400 * 300];
            lr_canvas rcv;

            expect(lr_pdf_page_count(p) == 1, "fallback page count");
            expect(lr_pdf_page_info(p, 0, &vw, &vh, &rot) == 0,
                   "rotated page info");
            expect(rot == 90, "rotate 90 reported");
            expect(fabsf(vw - 400.0f) < 0.01f &&
                       fabsf(vh - 300.0f) < 0.01f,
                   "visual size swapped by rotation");
            memset(rbuf, 0x55, sizeof(rbuf));
            lr_canvas_init(&rcv, rbuf, 400, 300);
            expect(lr_pdf_render_page(p, 0, &rcv, 255, 0, 1.0f, 0.0f, 0.0f) ==
                       0,
                   "render rotated page");
            /* /Rotate 90: PDF (x,y) -> device (y, x), so rect (0..100,
             * 0..50) lands at device x 0..50, y 0..100. */
            expect(px(rbuf, 400, 25, 50) < 30, "rotated rect is dark");
            expect(px(rbuf, 400, 150, 150) > 240, "rotated page paper");
            lr_pdf_close(p);
        }
    }

    /* ---- file-backed open (mmap path) with a multi-megabyte file ----- */
    lr_buf_init(&b);
    build_pdf_pad(&b, 0, 8u * 1024u * 1024u);
    {
        const char *tmp = "pdf_test_tmp_file.pdf";
        FILE *f = fopen(tmp, "wb");

        expect(f != NULL, "create temp PDF");
        if (f) {
            size_t wrote = fwrite(b.p, 1, b.len, f);

            fclose(f);
            expect(wrote == b.len, "write temp PDF");
            p = lr_pdf_open_file(tmp, err, sizeof(err));
            expect(p != NULL, "open file-backed PDF");
            if (p) {
                memset(img, 0x55, sizeof(img));
                lr_canvas_init(&cv, img, 200, 100);
                expect(lr_pdf_render_page(p, 0, &cv, 255, 0, 1.0f, 0.0f,
                                          0.0f) == 0,
                       "render file-backed page");
                expect(px(img, 200, 50, 30) < 30,
                       "file-backed rect is dark");
                lr_pdf_close(p);
            }
            remove(tmp);
        }
        p = lr_pdf_open_file("pdf_test_missing_file.pdf", err, sizeof(err));
        expect(p == NULL, "missing PDF file is rejected");
    }
    lr_buf_free(&b);

    if (failures) {
        fprintf(stderr, "pdf_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("pdf_test: ok\n");
    return 0;
}
