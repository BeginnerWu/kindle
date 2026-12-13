/*
 * font_test — checks the bundled font the way the device does.
 *
 * The failure this exists for: a face can contain the codepoint for 中 and
 * still be undrawable (CFF/OTF outlines), which turned a whole book into
 * boxes on the Kindle. So the test insists on a real bitmap, real advances,
 * and a layout that keeps punctuation off the start of a line.
 */

#include <stdio.h>
#include <string.h>

#include "font.h"
#include "text.h"

static const char kText[] =
    "轻阅读的排版测试：这一段用来确认中文字形真的被栅格化，而不是画成方框。"
    "标点不能出现在行首，比如「引号」、句号。还有 ASCII 混排 word wrap。\n";

static int advance_bridge(void *ctx, uint32_t cp)
{
    return lr_font_advance((lr_font *)ctx, cp);
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "package/fonts/wqy-microhei.ttc";
    lr_font *f;
    lr_bitmap bm;
    lr_layout lay;
    int em;
    int i;
    int rc = 0;

    f = lr_font_open(path, 22);
    if (!f) {
        fprintf(stderr, "font_test: cannot open %s\n", path);
        return 1;
    }
    em = lr_font_px(f);

    if (lr_font_ascent(f) <= 0) {
        fprintf(stderr, "font_test: ascent %d\n", lr_font_ascent(f));
        rc = 1;
    }

    /* The exact check that was missing: index != 0 is not enough. */
    if (!lr_font_can_render(f, 0x4E2D)) { /* 中 */
        fprintf(stderr, "font_test: font cannot rasterise 中 (CFF outlines?)\n");
        rc = 1;
    }
    if (!lr_font_can_render(f, 'A')) {
        fprintf(stderr, "font_test: font cannot rasterise 'A'\n");
        rc = 1;
    }
    /* Negative control: a private-use codepoint that no real font maps. */
    if (lr_font_can_render(f, 0xE000)) {
        fprintf(stderr, "font_test: claims a glyph it does not have\n");
        rc = 1;
    }

    if (lr_font_bitmap(f, 0x4E2D, &bm) != 0 || !bm.bm || bm.w < em / 2 ||
        bm.h < em / 2) {
        fprintf(stderr, "font_test: 中 bitmap is %dx%d\n", bm.w, bm.h);
        rc = 1;
    }

    if (lr_font_advance(f, 0x4E2D) < em * 8 / 10) {
        fprintf(stderr, "font_test: 中 advance %d for a %d px face\n",
                lr_font_advance(f, 0x4E2D), em);
        rc = 1;
    }

    if (lr_layout_run(&lay, kText, sizeof(kText) - 1, advance_bridge, f, 480,
                      em * 2, em * 2 * 6, em * 2) != 0) {
        fprintf(stderr, "font_test: layout rejected its arguments\n");
        lr_font_close(f);
        return 1;
    }

    if (lay.nlines < 2) {
        fprintf(stderr, "font_test: %d lines for %u bytes at 480 px\n",
                lay.nlines, (unsigned)(sizeof(kText) - 1));
        rc = 1;
    }

    /* Layout must use the real advances: a line of CJK text is roughly
     * width/em characters, not some fixed guess. */
    for (i = 0; i < lay.nlines; i++) {
        size_t n = lay.lines[i].end - lay.lines[i].start;
        size_t at = lay.lines[i].start;
        uint32_t cp;
        size_t j = at;

        if (n > 96) {
            fprintf(stderr, "font_test: line %d is %u bytes\n", i,
                    (unsigned)n);
            rc = 1;
        }
        if (i > 0 && at < sizeof(kText) - 1 &&
            lr_utf8_next(kText, sizeof(kText) - 1, &j, &cp) &&
            lr_no_line_start(cp)) {
            fprintf(stderr, "font_test: line %d starts with U+%04X\n", i,
                    (unsigned)cp);
            rc = 1;
        }
    }

    lr_layout_free(&lay);
    lr_font_close(f);

    if (rc == 0) {
        printf("font_test: ok\n");
    }
    return rc;
}
