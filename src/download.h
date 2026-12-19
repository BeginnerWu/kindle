/*
 * download.h — PDF downloads with Range resume and a persistent queue.
 *
 * Files live next to the rest of a book's cache:
 *
 *   cache/books/<id>/book.pdf        completed original PDF
 *   cache/books/<id>/book.pdf.part   partial download (resumable)
 *   cache/books/<id>/pdf.json        title/author/state/total metadata
 *
 * The metadata record is what makes a download survive a restart: a queued
 * book has pdf.json but no file yet, a paused one keeps its .part bytes and
 * resumes with `Range: bytes=<part size>-` on the next run.
 */

#ifndef LR_DOWNLOAD_H
#define LR_DOWNLOAD_H

#include "api.h"
#include "lr.h"
#include "net.h"

enum {
    LR_DL_NONE = 0,
    LR_DL_QUEUED,
    LR_DL_PARTIAL,
    LR_DL_DONE,
    LR_DL_FAILED
};

typedef struct {
    int book_id;
    char title[LR_BOOK_TITLE];
    char author[LR_BOOK_AUTHOR];
    long got;
    long total; /* -1 when the server did not report it */
    int state;
    char err[160];
} lr_dl_item;

/* Progress callback while a download streams. `got`/`total` in item are up to
 * date. Return non-zero to cancel (partial bytes stay for a later resume). */
typedef int (*lr_dl_progress_fn)(void *ctx, const lr_dl_item *item);

int lr_dl_pdf_path(int book_id, char *out, size_t cap);
int lr_dl_part_path(int book_id, char *out, size_t cap);
int lr_dl_meta_path(int book_id, char *out, size_t cap);

/* 1 when a non-empty book.pdf exists; *size (if non-NULL) gets its bytes. */
int lr_dl_has_pdf(int book_id, long *size);

/* Loads pdf.json and reconciles the state with the files on disk. Returns 0
 * on a hit, -1 when there is no record for the book. */
int lr_dl_get(int book_id, lr_dl_item *out);

/* Creates/updates a queue record. An already completed book stays DONE; a
 * partial download keeps its bytes and becomes PARTIAL. */
int lr_dl_queue_add(int book_id, const char *title, const char *author);

/* All records (queued, partial, failed, done) sorted by book id. Returns the
 * count; caller frees *out. */
int lr_dl_list(lr_dl_item **out);

/* Deletes book.pdf, the .part file and pdf.json. */
int lr_dl_remove(int book_id);

/* Downloads or resumes one record. `stopped` is polled while streaming so
 * SIGTERM finishes promptly. Returns 0 when complete, 1 when cancelled, -1
 * on error (err filled, state FAILED, partial bytes kept). */
int lr_dl_fetch_one(lr_net *net, int book_id, lr_dl_progress_fn cb, void *ctx,
                    int (*stopped)(void *), void *sctx, char *err,
                    size_t cap);

/* Total bytes of all completed PDFs (for the storage line). */
unsigned long long lr_dl_total_size(void);

#endif /* LR_DOWNLOAD_H */
