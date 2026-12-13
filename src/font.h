/*
 * font.h — TrueType rasterisation with a small glyph cache.
 *
 * stb_truetype is used instead of FreeType on purpose: no external library to
 * cross-compile, no ABI to match, and CJK glyphs at reading sizes look fine.
 * The font file is mmap'ed, so a 20 MB CJK TTF does not cost 20 MB of RAM.
 */

#ifndef LR_FONT_H
#define LR_FONT_H

#include "lr.h"

typedef struct lr_font lr_font;

typedef struct {
    const unsigned char *bm; /* 8bpp alpha, NULL for blank glyphs */
    int w;
    int h;
    int x0; /* bitmap left offset from pen position */
    int y0; /* bitmap top offset from baseline (negative = above) */
    int advance;
} lr_bitmap;

lr_font *lr_font_open(const char *path, int px);
void lr_font_close(lr_font *f);

int lr_font_px(const lr_font *f);
int lr_font_ascent(const lr_font *f);
int lr_font_descent(const lr_font *f);
int lr_font_line_gap(const lr_font *f);

/* Pen advance for one codepoint, in pixels. */
int lr_font_advance(lr_font *f, uint32_t cp);
/* Rasterised glyph, cached. Returns 0 on success. */
int lr_font_bitmap(lr_font *f, uint32_t cp, lr_bitmap *out);

/* 1 when the font actually has a glyph for cp (not .notdef). */
int lr_font_has(lr_font *f, uint32_t cp);

/* Picks a usable TrueType font: `explicit_path` when it loads, otherwise the
 * best candidate from the usual Kindle locations. Fills out/cap and returns 1
 * on success. need_cjk prefers a face that covers 中/文.
 *
 * Nothing is bundled with the app on purpose: a CJK TTF is 10–20 MB, and the
 * firmware already ships one. */
int lr_font_find(const char *explicit_path, int need_cjk, char *out,
                 size_t cap);
/* Debug dump of every font candidate, for `lightreader --fonts`. */
void lr_font_list(void);

#endif /* LR_FONT_H */
