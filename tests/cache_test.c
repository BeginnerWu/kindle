/*
 * cache_test.c — the offline cache round-trips.
 *
 * The data directory is redirected to a fresh temp directory with
 * lr_paths_init(), so the test never touches /mnt/us.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cache.h"
#include "config.h"
#include "json.h"

static int g_fail;

static void expect(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        g_fail++;
    }
}

int main(void)
{
    char tmpl[] = "/tmp/lr_cache_XXXXXX";
    char *dir;
    char *html = NULL;
    size_t hlen = 0;
    lr_toc toc;
    lr_toc got;
    lr_book books[2];
    lr_book *bout = NULL;
    int bcount = 0;
    lr_progress p;
    lr_progress pout;
    const char *chap = "<p>\xe4\xb8\xad\xe6\x96\x87 test</p>";

    dir = mkdtemp(tmpl);
    if (!dir) {
        printf("cache_test: cannot create a temp dir\n");
        return 1;
    }
    lr_paths_init(dir, dir);

    /* Misses first, and misses must never return stale data. */
    expect(lr_cache_chapter_get(7, 0, &html, &hlen) == -1, "chapter miss");
    expect(html == NULL && hlen == 0, "miss clears outputs");
    expect(lr_cache_toc_get(7, &got) == -1, "toc miss");
    expect(lr_cache_shelf_get(&bout, &bcount) == -1, "shelf miss");
    expect(bout == NULL && bcount == 0, "shelf miss clears outputs");
    expect(lr_cache_progress_get(7, &pout) == -1, "progress miss");

    /* Chapters: raw bytes, and a rewrite replaces the old file. */
    expect(lr_cache_chapter_put(7, 3, chap, strlen(chap)) == 0,
           "chapter put");
    expect(lr_cache_chapter_get(7, 3, &html, &hlen) == 0, "chapter hit");
    expect(hlen == strlen(chap) && memcmp(html, chap, hlen) == 0,
           "chapter bytes round-trip");
    free(html);
    html = NULL;
    expect(lr_cache_chapter_put(7, 3, "short", 5) == 0,
           "chapter rewrite");
    expect(lr_cache_chapter_get(7, 3, &html, &hlen) == 0 && hlen == 5 &&
               memcmp(html, "short", 5) == 0,
           "chapter holds the new bytes");
    free(html);
    html = NULL;
    expect(lr_cache_chapter_get(7, 4, &html, &hlen) == -1,
           "other chapter still missing");
    expect(lr_cache_chapter_get(8, 3, &html, &hlen) == -1,
           "other book still missing");

    /* TOC with CJK, href and line ranges, as both epub and txt use. */
    memset(&toc, 0, sizeof(toc));
    snprintf(toc.title, sizeof(toc.title), "%s", "三体");
    snprintf(toc.format, sizeof(toc.format), "%s", "epub");
    toc.total_lines = 12345;
    toc.count = 2;
    toc.items = lr_xmalloc(2 * sizeof(*toc.items));
    memset(toc.items, 0, 2 * sizeof(*toc.items));
    snprintf(toc.items[0].title, sizeof(toc.items[0].title), "%s", "第一章");
    snprintf(toc.items[0].href, sizeof(toc.items[0].href), "%s",
             "text/part0001.html");
    toc.items[0].line = 0;
    snprintf(toc.items[1].title, sizeof(toc.items[1].title), "%s", "第二章");
    snprintf(toc.items[1].href, sizeof(toc.items[1].href), "%s", "");
    toc.items[1].line = 512;
    expect(lr_cache_toc_put(7, &toc) == 0, "toc put");
    memset(&got, 0, sizeof(got));
    expect(lr_cache_toc_get(7, &got) == 0, "toc hit");
    expect(strcmp(got.title, "三体") == 0, "toc title");
    expect(strcmp(got.format, "epub") == 0, "toc format");
    expect(got.total_lines == 12345, "toc total_lines");
    expect(got.count == 2, "toc count");
    if (got.count == 2) {
        expect(strcmp(got.items[0].title, "第一章") == 0, "toc item title");
        expect(strcmp(got.items[0].href, "text/part0001.html") == 0,
               "toc item href");
        expect(got.items[1].line == 512, "toc item line");
        expect(got.items[1].href[0] == '\0', "empty href stays empty");
    }
    free(got.items);
    free(toc.items);

    /* Shelf. */
    memset(books, 0, sizeof(books));
    books[0].id = 11;
    snprintf(books[0].title, sizeof(books[0].title), "%s", "三体");
    snprintf(books[0].author, sizeof(books[0].author), "%s", "刘慈欣");
    snprintf(books[0].chapter_title, sizeof(books[0].chapter_title), "%s",
             "第二章");
    books[0].chapter_index = 1;
    books[0].progress_percent = 12.5;
    books[0].last_read = 1797929950537LL;
    snprintf(books[0].cover, sizeof(books[0].cover), "%s",
             "/images/cover_11.jpg");
    books[0].mtime = 1700000000;
    books[0].total_lines = 999;
    books[0].in_bookshelf = 1;
    books[1].id = 12;
    snprintf(books[1].title, sizeof(books[1].title), "%s", "Empty");
    expect(lr_cache_shelf_put(books, 2) == 0, "shelf put");
    expect(lr_cache_shelf_get(&bout, &bcount) == 0, "shelf hit");
    expect(bcount == 2, "shelf count");
    if (bcount == 2) {
        expect(bout[0].id == 11 && strcmp(bout[0].title, "三体") == 0,
               "shelf title");
        expect(strcmp(bout[0].author, "刘慈欣") == 0, "shelf author");
        expect(strcmp(bout[0].chapter_title, "第二章") == 0,
               "shelf chapter title");
        expect(bout[0].chapter_index == 1, "shelf chapter index");
        expect(bout[0].progress_percent > 12.49 &&
                   bout[0].progress_percent < 12.51,
               "shelf progress");
        expect(bout[0].last_read == 1797929950537LL,
               "shelf last_read 64-bit round-trip");
        expect(bout[1].last_read == 0, "old/missing shelf last_read is zero");
        expect(bout[0].mtime == 1700000000, "shelf mtime");
        expect(bout[0].total_lines == 999, "shelf total lines");
        expect(strcmp(bout[0].cover, "/images/cover_11.jpg") == 0,
               "shelf cover");
        expect(bout[1].cover[0] == '\0', "missing cover stays empty");
        expect(bout[1].id == 12 && bout[1].title[0] == 'E', "second book");
    }
    free(bout);
    bout = NULL;

    /* Progress keeps the App unit: chapter percent 0..100 with one decimal. */
    memset(&p, 0, sizeof(p));
    p.chapter_index = 4;
    snprintf(p.chapter_title, sizeof(p.chapter_title), "%s", "第五章");
    p.chapter_percent = 37.5;
    p.progress_percent = 23.44;
    p.scroll_top = 0;
    p.last_read = 1797863704778LL;
    p.pending = 1;
    expect(lr_cache_progress_put(7, &p) == 0, "progress put");
    memset(&pout, 0, sizeof(pout));
    expect(lr_cache_progress_get(7, &pout) == 0, "progress hit");
    expect(pout.chapter_index == 4, "progress chapter");
    expect(strcmp(pout.chapter_title, "第五章") == 0, "progress title");
    expect(pout.chapter_percent > 37.49 && pout.chapter_percent < 37.51,
           "progress percent");
    expect(pout.progress_percent > 23.43 && pout.progress_percent < 23.45,
           "progress percent");
    expect(pout.pending == 1, "progress pending flag");
    expect(pout.last_read == 1797863704778LL,
           "progress last_read 64-bit round-trip");
    expect(lr_cache_progress_get(8, &pout) == -1, "progress is per book");

    /* Bookmarks: a missing file and a corrupt file are misses; a list with
     * UTF-8 fields round-trips and an empty list is a real hit. */
    {
        lr_bookmark bm[2];
        lr_bookmark *bmout = NULL;
        int bmn = -1;
        const char *base = lr_data_path("cache");
        char path[700];
        FILE *f;

        expect(lr_cache_bookmarks_get(7, &bmout, &bmn) == -1,
               "bookmarks miss");
        expect(bmout == NULL && bmn == 0, "bookmarks miss clears outputs");

        memset(bm, 0, sizeof(bm));
        bm[0].id = 501;
        bm[0].chapter_index = 1;
        snprintf(bm[0].chapter_title, sizeof(bm[0].chapter_title), "%s",
                 "第二章");
        bm[0].scroll_top = 0;
        snprintf(bm[0].text_preview, sizeof(bm[0].text_preview), "%s",
                 "你好 \"quoted\" 世界");
        bm[0].chapter_percent = 42.5;
        snprintf(bm[0].anchor_text, sizeof(bm[0].anchor_text), "%s", "你好");
        bm[0].created_at = 1700000100;
        bm[1].id = 502;
        bm[1].chapter_index = 2;
        snprintf(bm[1].chapter_title, sizeof(bm[1].chapter_title), "%s",
                 "第三章");
        bm[1].chapter_percent = 80.0;
        expect(lr_cache_bookmarks_put(7, bm, 2) == 0, "bookmarks put");
        expect(lr_cache_bookmarks_get(7, &bmout, &bmn) == 0,
               "bookmarks hit");
        expect(bmn == 2 && bmout != NULL, "bookmarks count");
        if (bmn == 2 && bmout) {
            expect(bmout[0].id == 501 && bmout[1].id == 502,
                   "bookmark ids");
            expect(bmout[0].chapter_index == 1, "bookmark chapter");
            expect(strcmp(bmout[0].chapter_title, "第二章") == 0,
                   "bookmark title");
            expect(strcmp(bmout[0].text_preview, "你好 \"quoted\" 世界") == 0,
                   "bookmark preview quotes and utf8");
            expect(bmout[0].chapter_percent > 42.49 &&
                       bmout[0].chapter_percent < 42.51,
                   "bookmark percent");
            expect(strcmp(bmout[0].anchor_text, "你好") == 0,
                   "bookmark anchor");
            expect(bmout[0].created_at == 1700000100L,
                   "bookmark created_at");
            expect(bmout[1].text_preview[0] == '\0' &&
                       bmout[1].anchor_text[0] == '\0',
                   "empty bookmark fields stay empty");
        }
        free(bmout);
        bmout = NULL;
        expect(lr_cache_bookmarks_get(8, &bmout, &bmn) == -1,
               "bookmarks are per book");

        expect(lr_cache_bookmarks_put(7, NULL, 0) == 0,
               "empty bookmarks put");
        expect(lr_cache_bookmarks_get(7, &bmout, &bmn) == 0 &&
                   bmout == NULL && bmn == 0,
               "empty bookmarks list is a hit");
        expect(lr_cache_bookmarks_put(7, NULL, 1) != 0,
               "NULL list with count rejected");

        snprintf(path, sizeof(path), "%s/books/7/bookmarks.json", base);
        f = fopen(path, "wb");
        expect(f != NULL, "bookmark file exists to corrupt");
        if (f) {
            fputs("[{\"id\":", f);
            fclose(f);
        }
        expect(lr_cache_bookmarks_get(7, &bmout, &bmn) == -1,
               "corrupt bookmark cache is a miss");
        expect(bmout == NULL && bmn == 0,
               "corrupt bookmark miss clears outputs");
    }

    /* Notes (highlights): a missing, foreign and torn file are misses; a
     * whole-book list with UTF-8 text round-trips and an empty list is a
     * real hit. */
    {
        lr_note nt[2];
        lr_note *ntout = NULL;
        int ntn = -1;
        const char *base = lr_data_path("cache");
        char path[700];
        FILE *f;

        expect(lr_cache_notes_get(7, &ntout, &ntn) == -1, "notes miss");
        expect(ntout == NULL && ntn == 0, "notes miss clears outputs");

        memset(nt, 0, sizeof(nt));
        nt[0].id = 901;
        nt[0].book_id = 7;
        nt[0].chapter_index = 1;
        snprintf(nt[0].text_content, sizeof(nt[0].text_content), "%s",
                 "第一段 \"引号\"");
        snprintf(nt[0].note_content, sizeof(nt[0].note_content), "%s",
                 "感想\n换行");
        snprintf(nt[0].style, sizeof(nt[0].style), "%s", "underline");
        snprintf(nt[0].color, sizeof(nt[0].color), "%s", "blue");
        nt[0].range_start = 3;
        nt[0].created_at = 1700000300;
        nt[1].id = 902;
        nt[1].book_id = 7;
        nt[1].chapter_index = 2;
        snprintf(nt[1].text_content, sizeof(nt[1].text_content), "%s",
                 "plain");
        snprintf(nt[1].style, sizeof(nt[1].style), "%s", "wavy");
        snprintf(nt[1].color, sizeof(nt[1].color), "%s", "blue");
        nt[1].range_start = 0;
        expect(lr_cache_notes_put(7, nt, 2) == 0, "notes put");
        expect(lr_cache_notes_get(7, &ntout, &ntn) == 0, "notes hit");
        expect(ntn == 2 && ntout != NULL, "notes count");
        if (ntn == 2 && ntout) {
            expect(ntout[0].id == 901 && ntout[1].id == 902, "note ids");
            expect(ntout[0].book_id == 7, "note book id");
            expect(ntout[0].chapter_index == 1, "note chapter");
            expect(strcmp(ntout[0].text_content, "第一段 \"引号\"") == 0,
                   "note text quotes and utf8");
            expect(strcmp(ntout[0].note_content, "感想\n换行") == 0,
                   "note content newline");
            expect(strcmp(ntout[0].style, "underline") == 0, "note style");
            expect(strcmp(ntout[0].color, "blue") == 0, "note color");
            expect(ntout[0].range_start == 3, "note range_start");
            expect(ntout[0].created_at == 1700000300L, "note created_at");
            expect(ntout[1].note_content[0] == '\0',
                   "empty note content stays empty");
            expect(strcmp(ntout[1].style, "wavy") == 0 &&
                       strcmp(ntout[1].color, "blue") == 0,
                   "second note style and color");
        }
        free(ntout);
        ntout = NULL;
        expect(lr_cache_notes_get(8, &ntout, &ntn) == -1,
               "notes are per book");

        expect(lr_cache_notes_put(7, NULL, 0) == 0, "empty notes put");
        expect(lr_cache_notes_get(7, &ntout, &ntn) == 0 && ntout == NULL &&
                   ntn == 0,
               "empty notes list is a hit");
        expect(lr_cache_notes_put(7, NULL, 1) != 0,
               "NULL notes with count rejected");

        snprintf(path, sizeof(path), "%s/books/7/notes.json", base);
        f = fopen(path, "wb");
        expect(f != NULL, "notes file exists to corrupt");
        if (f) {
            fputs("[{\"id\":901,", f);
            fclose(f);
        }
        expect(lr_cache_notes_get(7, &ntout, &ntn) == -1,
               "corrupt notes cache is a miss");
        expect(ntout == NULL && ntn == 0,
               "corrupt notes miss clears outputs");
    }

    /* A torn or foreign file is a miss, never garbage on screen. */
    {
        const char *base = lr_data_path("cache");
        char path[700];
        FILE *f;

        snprintf(path, sizeof(path), "%s/books/7/toc.json", base);
        f = fopen(path, "wb");
        expect(f != NULL, "toc file exists to corrupt");
        if (f) {
            fputs("{\"title\":", f);
            fclose(f);
        }
        memset(&got, 0, sizeof(got));
        expect(lr_cache_toc_get(7, &got) == -1, "corrupt toc is a miss");
        expect(got.items == NULL && got.count == 0, "corrupt toc leaves empty");
    }

    /* Binary blobs keep their bytes exactly (a cover is not JSON). */
    {
        static const unsigned char raw[] = {0x00, 0xFF, 0x10, 0x7F, 0x80, 0x01};
        char *data = NULL;
        size_t len = 0;

        expect(lr_cache_blob_put(7, "cover.img", raw, sizeof(raw)) == 0,
               "blob put");
        expect(lr_cache_blob_get(7, "cover.img", &data, &len) == 0,
               "blob hit");
        expect(len == sizeof(raw) && data &&
                   memcmp(data, raw, sizeof(raw)) == 0,
               "blob bytes round trip");
        free(data);
        data = NULL;

        expect(lr_cache_blob_get(7, "../escape", &data, &len) == -1,
               "blob rejects ..");
        expect(lr_cache_blob_get(7, "a/b", &data, &len) == -1,
               "blob rejects slashes");
        expect(lr_cache_blob_get(8, "cover.img", &data, &len) == -1,
               "blob is per book");
        expect(lr_cache_blob_put(7, "empty.bin", raw, 0) == -1,
               "empty blob rejected");
    }

    if (g_fail) {
        printf("cache_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("cache_test: ok\n");
    return 0;
}
