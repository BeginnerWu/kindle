/*
 * pdf.h — a small, self-contained PDF parser and page rasteriser.
 *
 * No third-party PDF library is linked: this covers the subset that books
 * produced by common office/ebook/scanning tools actually use:
 *   - classic xref tables and PDF 1.5 xref streams / object streams
 *   - Flate (with PNG/TIFF predictors), LZW, ASCIIHex, ASCII85, RunLength
 *   - page tree, inherited boxes/resources, /Rotate multiples of 90
 *   - paths (fill/stroke), text (TrueType and CID TrueType embedded fonts,
 *     with a fallback face mapped through ToUnicode / WinAnsi), images
 *     (DCT/JPEG through stb_image, raw/Flate samples, inline images),
 *     Form XObjects, ExtGState alpha
 *
 * Encrypted PDFs are rejected with a readable error.
 */

#ifndef LR_PDF_H
#define LR_PDF_H

#include "lr.h"
#include "ui.h"

typedef struct lr_pdf lr_pdf;

/* Both return NULL on failure with err filled. lr_pdf_open_mem keeps its own
 * copy of the bytes, so the caller may free its buffer right away. */
lr_pdf *lr_pdf_open_mem(const unsigned char *data, size_t len, char *err,
                        size_t cap);
lr_pdf *lr_pdf_open_file(const char *path, char *err, size_t cap);
void lr_pdf_close(lr_pdf *p);

int lr_pdf_page_count(const lr_pdf *p);

/* Visual page size in points after /Rotate (rotation is 0/90/180/270), and
 * the rotation itself when rotate is non-NULL. */
int lr_pdf_page_info(lr_pdf *p, int index, float *vw, float *vh, int *rotate);

/* Fallback face for text whose embedded font is missing or cannot be parsed
 * (standard Type1/CFF fonts, CID fonts without an embedded TrueType face). */
void lr_pdf_set_fallback_font(lr_pdf *p, const char *font_path);

/* Renders page `index` onto canvas c, filling it with `paper` first. PDF
 * colours are mapped between `ink` (PDF black) and `paper` (PDF white), so
 * the page follows the reader theme. `scale` is pixels per point; (ox, oy) is
 * the canvas pixel where the visual page's top-left corner lands. */
int lr_pdf_render_page(lr_pdf *p, int index, lr_canvas *c,
                       unsigned char paper, unsigned char ink, float scale,
                       float ox, float oy);

#endif /* LR_PDF_H */
