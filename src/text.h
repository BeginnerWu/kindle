/*
 * text.h — line breaking and pagination.
 *
 * The layout only stores byte ranges per line; glyphs are rasterised at draw
 * time. That keeps a 50-page chapter to a few kilobytes of metadata and lets
 * font size changes re-layout without keeping two copies of the text.
 */

#ifndef LR_TEXT_H
#define LR_TEXT_H

#include "font.h"
#include "lr.h"

typedef struct {
    size_t start; /* byte offset into the text */
    size_t end;
} lr_line;

typedef struct {
    lr_line *lines;
    int nlines;
    int *pages; /* pages[i] = first line index of page i */
    int npages;
} lr_layout;

/* Injected metrics so the host self-test can lay out text without a font. */
typedef int (*lr_advance_fn)(void *ctx, uint32_t cp);

/* A block illustration travels through the text as a marker paragraph:
 * "\x01" src "\x02" (LR_IMG_MARK / LR_IMG_END in lr.h). html.c writes it, the
 * typesetter gives it a line of its own (and a page of its own), and the
 * reader draws the decoded bitmap. */
int lr_line_is_image(const char *text, size_t start, size_t end);

/* Returns 0 on success. indent_px applies to the first line of a paragraph. */
int lr_layout_run(lr_layout *l, const char *text, size_t len, lr_advance_fn adv,
                  void *ctx, int width, int line_h, int max_height,
                  int indent_px);
void lr_layout_free(lr_layout *l);

#endif /* LR_TEXT_H */
