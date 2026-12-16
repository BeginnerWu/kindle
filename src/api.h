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
#define LR_BM_PREVIEW 512
#define LR_BM_ANCHOR 160
#define LR_BM_MAX 1000
#define LR_FOLDER_NAME 64
#define LR_FOLDER_MAX 64

typedef struct {
    int id;
    char name[LR_FOLDER_NAME];
    int count; /* book_count, as reported by the server (may be 0) */
} lr_folder;

typedef struct {
    int id;
    char title[LR_BOOK_TITLE];
    char author[LR_BOOK_AUTHOR];
    char chapter_title[LR_BOOK_CTITLE];
    char cover[256]; /* server path, e.g. /images/cover_144.jpg */
    int chapter_index;
    double progress_percent;
    long mtime;
    long total_lines;
    int in_bookshelf;
    int bookshelf_folder_id; /* 0 / absent when the book is not in a folder */
} lr_book;

/* One row of GET /api/books/{id}/bookmarks. chapter_percent uses the App's
 * 0..100 unit (one decimal), the same as lr_progress.chapter_percent. */
typedef struct {
    int id;
    int chapter_index;
    char chapter_title[LR_BOOK_CTITLE];
    long scroll_top;
    char text_preview[LR_BM_PREVIEW];
    double chapter_percent;
    char anchor_text[LR_BM_ANCHOR];
    long created_at;
} lr_bookmark;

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
    /* Percent of the current chapter, 0..100 with one decimal: the App writes
     * round(cur / (total - 1) * 1000) / 10, and the server stores that as-is
     * (real rows look like 77.3, not 0.773). */
    double chapter_percent;
    /* Whole book, 0..100. */
    double progress_percent;
    long scroll_top;
    int in_bookshelf;
    /* Local only: 1 when cache/progress.json holds a position the server has
     * not accepted yet (saved offline, throttled or failed). Never sent. */
    int pending;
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

/* GET /api/books/bookshelf/folders. Used by the shelf's "tap the title to
 * switch folder" filter; a server without folders answers with an empty
 * array, which is success. */
int lr_api_shelf_folders(lr_net *n, lr_folder **out, int *count,
                         char *err, size_t cap);
void lr_api_folders_free(lr_folder *folders);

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

/* POST /api/books/{id}/progress.
 *
 * The server limits normal saves to one per 30 s. Inside that window it still
 * answers HTTP 200, but with {"saved":false,"reason":"throttled",
 * "next_save_in":N}, and stores nothing. The App sends "force":true when it
 * leaves the reader (and every 180 s), which bypasses the limit.
 *
 * Returns 0 when the server stored the progress, 1 when it refused as
 * throttled (retry_after_s receives the wait, if non-NULL), -1 on error. */
int lr_api_progress_put(lr_net *n, int book_id, const lr_progress *p,
                        int force, int *retry_after_s, char *err, size_t cap);

/* GET /api/books/{id}/bookmarks. An empty list is success with *out = NULL and
 * *count = 0. The caller frees *out with lr_api_bookmarks_free(). */
int lr_api_bookmarks(lr_net *n, int book_id, lr_bookmark **out, int *count,
                     char *err, size_t cap);
void lr_api_bookmarks_free(lr_bookmark *bms);

/* POST /api/books/{id}/bookmarks. new_id (may be NULL) receives the server's
 * id when the reply carries one. */
int lr_api_bookmark_add(lr_net *n, int book_id, const lr_bookmark *bm,
                        int *new_id, char *err, size_t cap);

/* DELETE /api/bookmarks/{bookmarkId}. */
int lr_api_bookmark_delete(lr_net *n, int bookmark_id, char *err, size_t cap);

/* GET one image (cover, illustration) and return the bytes untouched. path is
 * a server path: "/images/cover_144.jpg" for covers, "/api/books/{id}/image?
 * path=..." for illustrations. The token is appended as a query parameter as
 * well as sent in the header, because the App's image loader can only do the
 * former and some static handlers only look at the query. */
int lr_api_fetch_binary(lr_net *n, const char *path, char **out, size_t *len,
                        char *err, size_t cap);

/* Cover path for a book, mirroring LrApi.coverUrl(): the book's "cover" field
 * when it is an absolute path, otherwise the per-book fallback. */
void lr_api_cover_path(int book_id, const char *cover, char *out, size_t cap);

#endif /* LR_API_H */
