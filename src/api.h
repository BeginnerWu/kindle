/*
 * api.h — the pieces of the server the Kindle reader actually needs.
 *
 * All calls take the connection built from config.ini: login, bookshelf, toc
 * (the server answers with an SSE stream but also with plain JSON when it
 * finishes quickly), one chapter, and progress in both directions.
 *
 * Buffers are fixed-size on purpose: a book title is a handful of characters
 * on a 512 MB device, and fixed fields keep the shelf screen simple.
 */

#ifndef LR_API_H
#define LR_API_H

#include "lr.h"
#include "net.h"

#define LR_BOOK_TITLE 200
#define LR_BOOK_AUTHOR 100
#define LR_BOOK_CTITLE 200
#define LR_TOC_TITLE 220
#define LR_TOC_HREF 400
#define LR_TOC_MAX 5000

typedef struct {
    int id;
    char title[LR_BOOK_TITLE];
    char author[LR_BOOK_AUTHOR];
    char chapter_title[LR_BOOK_CTITLE];
    int chapter_index;
    double progress_percent;
    long mtime;
    long total_lines;
    int in_bookshelf;
} lr_book;

typedef struct {
    char title[LR_TOC_TITLE];
    char href[LR_TOC_HREF];
    long line;
} lr_toc_item;

typedef struct {
    char title[LR_BOOK_TITLE];
    char format[24];
    long total_lines;
    lr_toc_item *items;
    int count;
} lr_toc;

typedef struct {
    int chapter_index;
    char chapter_title[LR_BOOK_CTITLE];
    /* Fraction of the current chapter, 0..1: this is what the App writes. */
    double chapter_percent;
    /* Whole book, 0..100. */
    double progress_percent;
    long scroll_top;
    int in_bookshelf;
} lr_progress;

/* Each returns 0 on success. Errors are written to err (UTF-8, shown on the
 * screen as-is). */

/* POST /api/auth/login. On success n->token is set. */
int lr_api_login(lr_net *n, const char *user, const char *pass,
                 char *err, size_t cap);

/* GET /api/books?in_bookshelf=1&limit=1000 */
int lr_api_bookshelf(lr_net *n, lr_book **out, int *count,
                     char *err, size_t cap);
void lr_api_books_free(lr_book *books);

/* GET /api/books/{id}/toc?stream=true */
int lr_api_toc(lr_net *n, int book_id, lr_toc *out, char *err, size_t cap);
void lr_api_toc_free(lr_toc *toc);

/* GET /api/books/{id}/chapter/{idx}. With a non-empty href the server picks
 * the file; otherwise the line range [start, end) is used. *content is
 * NUL-terminated UTF-8 (HTML or plain text) and must be freed. */
int lr_api_chapter(lr_net *n, int book_id, int chapter_index,
                   const char *href, long start, long end,
                   char **content, size_t *len, char *err, size_t cap);

/* GET /api/books/{id}/progress. A 404 means "no progress yet" and returns 0
 * with a zeroed struct. */
int lr_api_progress_get(lr_net *n, int book_id, lr_progress *out,
                        char *err, size_t cap);

/* POST /api/books/{id}/progress */
int lr_api_progress_put(lr_net *n, int book_id, const lr_progress *p,
                        char *err, size_t cap);

#endif /* LR_API_H */
