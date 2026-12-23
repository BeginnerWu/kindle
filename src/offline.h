/*
 * offline.h — manual offline cache + unified cache status.
 *
 * One record covers both strategies:
 *   - text / EPUB / TXT books: toc.json + ch<i>.html from the current reading
 *     chapter onward (earlier chapters are not needed for offline reading) +
 *     their illustrations (img_<hash>.bin) + best-effort cover / bookmarks /
 *     notes; without local progress the range starts at chapter 0;
 *   - PDF books: the existing Range-resumable book.pdf download.
 *
 * Progress is recorded in cache/books/<id>/offline.json for text books; PDF
 * status comes from download.c (pdf.json / book.pdf). Deleting a book's cache
 * removes everything under cache/books/<id>/ except progress.json.
 */

#ifndef LR_OFFLINE_H
#define LR_OFFLINE_H

#include "api.h"
#include "cache.h"
#include "lr.h"
#include "net.h"

enum {
    LR_OFF_CACHE_NONE = 0,
    LR_OFF_CACHE_PARTIAL,
    LR_OFF_CACHE_COMPLETE,
    LR_OFF_CACHE_PDF_PARTIAL,
    LR_OFF_CACHE_PDF_DONE
};

enum { LR_OFF_FMT_UNKNOWN = 0, LR_OFF_FMT_TEXT, LR_OFF_FMT_PDF };

/* Return codes of lr_offline_cache_book(). */
enum {
    LR_OFFLINE_OK = 0,
    LR_OFFLINE_PARTIAL = 1,
    LR_OFFLINE_CANCELLED = 2,
    LR_OFFLINE_IS_PDF = 3,
    LR_OFFLINE_ERR = -1
};

typedef struct {
    int book_id;
    char title[LR_BOOK_TITLE];
    char author[LR_BOOK_AUTHOR];
    char cover[256];
    int format;  /* LR_OFF_FMT_* */
    int state;   /* LR_OFF_CACHE_* */
    int pdf_state; /* LR_DL_* when the PDF record exists, 0 otherwise */
    int start_chapter; /* first cached chapter, 0-based (0 for old manifests) */
    int chapters_total;
    int chapters_done;
    int images_done;
    int images_failed;
    long got;        /* PDF bytes on disk (when format == PDF) */
    long total;      /* PDF expected size, -1 unknown */
    long long bytes; /* total cache bytes for this book */
    int has_cache;   /* any cached content (excluding progress.json) */
    char err[160];
} lr_offline_item;

typedef struct {
    lr_offline_item item;
    int chapters_total;
    int chapters_done;
    int images_done;
    int images_failed;
    char stage[160];
} lr_offline_progress;

/* Returns non-zero to cancel the cache run (partial bytes/chapters stay). */
typedef int (*lr_offline_progress_fn)(void *ctx,
                                      const lr_offline_progress *p);

/* Status for one book. `book` may be NULL for a cached-only book; shelf
 * fields (title / author / cover) are used when available. Always returns 0
 * and fills out (state NONE when nothing is cached). */
int lr_offline_get(const lr_book *book, int book_id, lr_offline_item *out);

/* Merged list: shelf books first (in shelf order), then cached-only books
 * sorted by book id. Returns the count; caller frees with
 * lr_offline_list_free(). */
int lr_offline_list(const lr_book *shelf, int nshelf, lr_offline_item **out);
void lr_offline_list_free(lr_offline_item *items);

/* Caches a text/EPUB/TXT book from the current local reading chapter (from
 * progress.json) through the end; earlier chapters are skipped. When there is
 * no local progress the range starts at chapter 0. Resumes from chapters and
 * images already on disk. Returns LR_OFFLINE_IS_PDF (without failing) when the
 * TOC says the book is a PDF; the caller then runs download.c's PDF flow. */
int lr_offline_cache_book(lr_net *net, int book_id, const char *title,
                          const char *author, const char *cover,
                          lr_offline_progress_fn cb, void *ctx,
                          int (*stopped)(void), char *err, size_t cap);

unsigned long long lr_offline_total_bytes(void);
int lr_offline_complete_count(void);

/* Server path for a chapter image src attribute, mirroring the App: absolute
 * API paths pass through, relative paths go through /api/books/{id}/image;
 * external hosts return 0 and an empty out. */
int lr_image_server_path(int book_id, const char *src, char *out, size_t cap);

#endif /* LR_OFFLINE_H */
