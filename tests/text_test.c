/*
 * text_test.c — layout regression tests that need no font and no device.
 *
 * The line breaker is the part of the reader most likely to regress silently:
 * a bad break rule shows up as one ugly page, not a crash. These tests pin the
 * invariants down so the host CI job catches it.
 */

#include <stdio.h>
#include <string.h>

#include "lr.h"
#include "text.h"

static int g_failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        g_failures++;
    }
}

/* Monospace stand-in: CJK is one em, everything else half an em. */
static int mono_advance(void *ctx, uint32_t cp)
{
    int em = *(int *)ctx;

    return lr_is_cjk(cp) ? em : (em + 1) / 2;
}

static int mono_measure(const char *s, size_t len, int em)
{
    size_t i = 0;
    int total = 0;

    while (i < len) {
        uint32_t cp;

        if (!lr_utf8_next(s, len, &i, &cp)) {
            break;
        }
        total += mono_advance(&em, cp);
    }
    return total;
}

static void test_utf8(void)
{
    static const uint32_t cps[] = { 'A', 0x4E2D, 0x2014, 0x1F600 };
    size_t i;

    for (i = 0; i < sizeof(cps) / sizeof(cps[0]); i++) {
        char buf[4];
        size_t n = lr_utf8_encode(cps[i], buf);
        size_t at = 0;
        uint32_t back = 0;

        check(lr_utf8_next(buf, n, &at, &back) == 1, "utf8 decode returns 1");
        check(back == cps[i], "utf8 round trip");
        check(at == n, "utf8 consumed the encoded length");
    }

    /* Invalid bytes must decode to U+FFFD and always advance, or layout would
     * spin forever on a truncated multi-byte sequence. */
    {
        const char bad[] = { (char)0xE4, (char)0xB8, 'x' };
        size_t at = 0;
        uint32_t cp = 0;

        check(lr_utf8_next(bad, sizeof(bad), &at, &cp) == 1, "truncated utf8 ok");
        check(at >= 1, "truncated utf8 advances");
    }
}

static void test_hard_break(void)
{
    static const char text[] = "abc\ndefg";
    lr_layout lay;
    int em = 10;

    check(lr_layout_run(&lay, text, sizeof(text) - 1, mono_advance, &em, 1000, 20,
                        400, 0) == 0, "layout accepts a wide page");
    check(lay.nlines == 2, "a newline ends the line");
    if (lay.nlines == 2) {
        check(lay.lines[0].start == 0 && lay.lines[0].end == 3, "first line range");
        check(lay.lines[1].end == 8, "second line reaches the end");
    }
    lr_layout_free(&lay);
}

static void test_empty(void)
{
    lr_layout lay;
    int em = 10;

    check(lr_layout_run(&lay, "", 0, mono_advance, &em, 500, 20, 400, 0) == 0,
          "empty text lays out");
    check(lay.npages == 1, "empty text has one page");
    check(lay.nlines <= 1, "empty text has at most one line");
    lr_layout_free(&lay);
}

static void test_narrow(void)
{
    /* One glyph per line, and it must terminate. */
    static const char text[] = "中文测试断行行为是否收敛";
    lr_layout lay;
    int em = 20;

    check(lr_layout_run(&lay, text, sizeof(text) - 1, mono_advance, &em, 1, 20,
                        400, 0) == 0, "narrow page lays out");
    check(lay.nlines >= 10, "narrow page puts one glyph per line");
    check(lay.npages >= 1, "narrow page has pages");
    lr_layout_free(&lay);
}

static void test_cjk_wrap(void)
{
    static const char text[] =
        "轻阅读排版自检：中文字符之间可以断行，标点不能出现在行首，"
        "例如“引号”、（括号）和句号。Second sentence mixes latin words, "
        "and a well-known hyphen-ated compound.";
    lr_layout lay;
    int em = 20;
    int width = 300;
    int i;

    check(lr_layout_run(&lay, text, sizeof(text) - 1, mono_advance, &em, width,
                        20, 400, 40) == 0, "cjk text lays out");
    check(lay.nlines > 1, "cjk text wraps");

    for (i = 0; i < lay.nlines; i++) {
        int w = mono_measure(text + lay.lines[i].start,
                             lay.lines[i].end - lay.lines[i].start, em);
        size_t at = lay.lines[i].start;
        uint32_t cp = 0;

        /* The first line of a paragraph may be indented, so it gets less
         * space; allow for that. */
        if (w > width) {
            printf("FAIL: line %d is %d px wide (limit %d)\n", i, w, width);
            g_failures++;
        }
        if (lay.lines[i].end > lay.lines[i].start &&
            lr_utf8_next(text, sizeof(text) - 1, &at, &cp)) {
            if (lr_no_line_start(cp)) {
                printf("FAIL: line %d starts with forbidden U+%04X\n", i,
                       (unsigned)cp);
                g_failures++;
            }
        }
        if (i + 1 < lay.nlines) {
            check(lay.lines[i + 1].start >= lay.lines[i].start,
                  "lines advance");
        }
    }

    for (i = 1; i < lay.npages; i++) {
        check(lay.pages[i] > lay.pages[i - 1], "page boundaries ascend");
        check(lay.pages[i] < lay.nlines, "page boundary inside the text");
    }
    check(lay.pages[0] == 0, "first page starts at line 0");

    lr_layout_free(&lay);
}

/* An illustration marker owns its line and its page, and the text after it
 * resumes on a fresh page instead of sharing the illustration's. */
static void test_image_pages(void)
{
    static const char text[] = "a\n\x01p.png\x02\nb";
    static const char text2[] = "a\nb\nc\n\x01p.png\x02\nd";
    lr_layout lay;
    int em = 10;

    check(lr_layout_run(&lay, text, sizeof(text) - 1, mono_advance, &em, 1000,
                        10, 20, 0) == 0, "image text lays out");
    check(lay.nlines == 3, "marker is its own line");
    if (lay.nlines == 3) {
        check(lay.lines[1].end - lay.lines[1].start == 7,
              "marker line covers the whole marker");
        check(lr_line_is_image(text, lay.lines[1].start, lay.lines[1].end),
              "marker line is detected");
        check(!lr_line_is_image(text, lay.lines[0].start, lay.lines[0].end),
              "text line is not a marker");
    }
    check(lay.npages == 3, "one page per text part around the marker");
    if (lay.npages == 3) {
        check(lay.pages[0] == 0 && lay.pages[1] == 1 && lay.pages[2] == 2,
              "image page boundaries");
    }
    lr_layout_free(&lay);

    /* Two lines fill a page; the marker gets the next one on its own. */
    check(lr_layout_run(&lay, text2, sizeof(text2) - 1, mono_advance, &em,
                        1000, 10, 20, 0) == 0, "image after a full page");
    check(lay.npages == 4, "text, image and tail are separate pages");
    if (lay.npages == 4) {
        check(lay.pages[1] == 2, "second page starts at the third line");
        check(lay.pages[2] == 3, "image page starts at the marker");
        check(lay.pages[3] == 4, "text resumes after the image");
    }
    lr_layout_free(&lay);
}

int main(void)
{
    test_utf8();
    test_hard_break();
    test_empty();
    test_narrow();
    test_cjk_wrap();
    test_image_pages();

    if (g_failures == 0) {
        printf("text_test: ok\n");
        return 0;
    }
    printf("text_test: %d failure(s)\n", g_failures);
    return 1;
}
