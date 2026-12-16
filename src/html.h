/*
 * html.h — chapter body to plain text for the typesetter.
 *
 * The server returns HTML for epub books and (mostly) plain text for txt
 * ones, so both are accepted. Output uses one '\n' per paragraph, which is
 * exactly what text.c treats as a hard break with a 2em first-line indent.
 *
 * <img> survives as a marker paragraph (LR_IMG_MARK src LR_IMG_END): text.c
 * gives it a line and a page, and reader.c draws the bitmap there.
 */

#ifndef LR_HTML_H
#define LR_HTML_H

#include "lr.h"

/* Returns a NUL-terminated UTF-8 string the caller frees, or NULL when the
 * input holds no text. len (may be NULL) receives the byte length. */
char *lr_html_to_text(const char *src, size_t len, size_t *out_len);

#endif /* LR_HTML_H */
