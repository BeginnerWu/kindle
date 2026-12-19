/*
 * cache.h — on-disk copy of everything already fetched, for offline reading.
 *
 * Layout under /mnt/us/lightreader/cache/ (the "clear cache" KUAL entry wipes
 * it):
 *
 *   books/<id>/toc.json        table of contents (same shape as our JSON)
 *   books/<id>/progress.json   last position known on this device
 *   books/<id>/ch<index>.html  chapter bytes exactly as the server sent them
 *   books/<id>/cover.img       cover bytes, so the shelf works offline
 *   books/<id>/img_<hash>.bin  chapter illustrations, same idea
 *   books/<id>/bookmarks.json  last bookmark list fetched for the book
 *   books/<id>/notes.json      last highlight/note list fetched for the book
 *   shelf.json                 last bookshelf listing
 *
 * Every get returns 0 on a hit and -1 on a miss (missing or unreadable file).
 * Puts are best effort: a cache that cannot be written (FAT full, permissions)
 * must never stop the reader, so callers ignore their return value.
 */

#ifndef LR_CACHE_H
#define LR_CACHE_H

#include "api.h"
#include "lr.h"

int lr_cache_chapter_get(int book_id, int chapter, char **html, size_t *len);
int lr_cache_chapter_put(int book_id, int chapter, const char *html,
                         size_t len);

int lr_cache_toc_get(int book_id, lr_toc *out);
int lr_cache_toc_put(int book_id, const lr_toc *toc);

int lr_cache_shelf_get(lr_book **out, int *count);
int lr_cache_shelf_put(const lr_book *books, int count);

int lr_cache_progress_get(int book_id, lr_progress *out);
int lr_cache_progress_put(int book_id, const lr_progress *p);

/* Last bookmark list fetched for a book. An empty list round-trips as a hit
 * (out = NULL, count = 0); a missing/corrupt file is a miss. */
int lr_cache_bookmarks_get(int book_id, lr_bookmark **out, int *count);
int lr_cache_bookmarks_put(int book_id, const lr_bookmark *bms, int count);

/* Highlight / note list cache. Same semantics as bookmarks: an empty list is
 * a hit (out = NULL, count = 0), a missing or corrupt file is a miss. */
int lr_cache_notes_get(int book_id, lr_note **out, int *count);
int lr_cache_notes_put(int book_id, const lr_note *notes, int count);

/* Raw bytes of an image already downloaded for a book: covers ("cover.img")
 * and chapter illustrations ("img_<hash>.bin"). The data is the original
 * compressed file, so a format the reader learns to decode later still works
 * from the same cache. A miss (missing, empty) returns -1. */
int lr_cache_blob_get(int book_id, const char *name, char **data, size_t *len);
int lr_cache_blob_put(int book_id, const char *name, const void *data,
                      size_t len);

/* ---- per-book offline cache helpers (v0.11.0) --------------------------- */

/* Image cache key for a chapter image src attribute. The reader and the
 * full-book offline downloader both use these, so an image fetched by the
 * downloader is found by the reader (and vice versa). */
unsigned long lr_image_src_hash(const char *src);
void lr_image_cache_name(const char *src, char *out, size_t cap);

int lr_cache_chapter_exists(int book_id, int chapter);
int lr_cache_blob_exists(int book_id, const char *name);

/* 1 when the book has any cached content besides progress.json. */
int lr_cache_book_has_content(int book_id);
/* Total bytes of all files under cache/books/<id>/ (0 when missing). */
long long lr_cache_book_size(int book_id);
/* Deletes every file of the book's cache except progress.json (and the
 * directory itself when only progress.json is not present). Returns 0 even
 * when the directory is already missing. */
int lr_cache_book_remove_content(int book_id);
/* Total bytes under cache/ (for the settings summary). */
unsigned long long lr_cache_total_size(void);

#endif /* LR_CACHE_H */
