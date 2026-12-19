/*
 * reader.h — the reading screen.
 *
 * Two sources feed it: a local text file (P1.0, kept for regression and for
 * `lightreader --local`) and a chapter streamed from the server (P1.1). The
 * screen, font and touch device are opened once by the caller so the shelf,
 * toc and reader share them.
 */

#ifndef LR_READER_H
#define LR_READER_H

#include "api.h"
#include "config.h"
#include "screen.h"

typedef struct {
    lr_net *net;
    int id;
    char title[LR_BOOK_TITLE];
    lr_toc *toc;
    /* 1 when the caller already knows there is no server: no network attempts,
     * read from the cache, keep progress on disk. */
    int offline;
} lr_book_session;

/* Local text file from cfg->text_file. Returns 0 on a normal exit. */
int lr_reader_run(lr_config *cfg);

/* lr_reader_run_book() result codes: 0 when the user returned to the shelf
 * (menu 关闭) or reading ended, LR_READER_TO_TOC when the reader menu asked
 * for the table of contents, and >1 on a startup failure. */
enum { LR_READER_TO_TOC = 1 };

/* Reads one book, starting at prog (may be NULL) and writing the last
 * position back into prog. */
int lr_reader_run_book(lr_config *cfg, lr_screen *scr,
                       lr_book_session *book, lr_progress *prog);

/* 1 when SIGINT/SIGTERM/SIGHUP asked the reader to stop. The caller of
 * lr_reader_run_book must quit too: the process as a whole was told to. */
int lr_reader_stopped(void);
/* Ask the reader loop to stop (used by Settings -> 返回 Kindle). */
void lr_reader_request_stop(void);

#endif /* LR_READER_H */
