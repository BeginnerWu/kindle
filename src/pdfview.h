/*
 * pdfview.h — full-screen PDF reader (built-in renderer, no third-party lib).
 *
 * Navigation: tap left/right thirds or swipe left/right to turn pages; tap
 * the central area to open the PDF menu (fit mode, crop margins, jump to a
 * page, close); tap the header band to open the global quick settings.
 * Progress is stored with chapter_index = 0 and chapter_percent as the page
 * percentage, matching what the App sends for PDFs.
 */

#ifndef LR_PDFVIEW_H
#define LR_PDFVIEW_H

#include "api.h"
#include "config.h"
#include "lr.h"
#include "net.h"
#include "screen.h"

/* Runs the PDF viewer until the user closes it (returns 0), the app is
 * stopped (returns 0), or the file cannot be opened (returns -1). */
int lr_pdf_run(lr_screen *scr, lr_config *cfg, lr_net *net, int book_id,
               const char *title, const char *path, int offline,
               lr_progress *prog, int (*stopped)(void));

#endif /* LR_PDFVIEW_H */
