/*
 * offline.c — manual current-chapter-onward offline cache (text/EPUB/TXT)
 * and the unified cache status used by the merged "离线缓存" manager.
 */
#include "offline.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "download.h"
#include "html.h"
#include "json.h"

typedef struct {
    int book_id;
    int state; /* LR_OFF_CACHE_COMPLETE / LR_OFF_CACHE_PARTIAL */
    char title[LR_BOOK_TITLE];
    char author[LR_BOOK_AUTHOR];
    char cover[256];
    char format[24];
    int start_chapter;
    int chapters_total;
    int chapters_done;
    int images_done;
    int images_failed;
    char err[160];
} off_manifest;

static void off_copy(char *dst, size_t cap, const char *src)
{
    size_t n;

    if (!cap) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int off_is_pdf_format(const char *fmt)
{
    if (!fmt) {
        return 0;
    }
    while (*fmt == ' ' || *fmt == '\t') {
        fmt++;
    }
    return (fmt[0] == 'p' || fmt[0] == 'P') &&
           (fmt[1] == 'd' || fmt[1] == 'D') &&
           (fmt[2] == 'f' || fmt[2] == 'F') &&
           (fmt[3] == '\0' || fmt[3] == ' ' || fmt[3] == '\t' ||
            fmt[3] == '\r' || fmt[3] == '\n');
}

static void off_manifest_path(int book_id, char *out, size_t cap)
{
    snprintf(out, cap, "%s/books/%d/offline.json", lr_data_path("cache"),
             book_id);
}

static int off_manifest_save(int book_id, const off_manifest *m)
{
    char dir[700];
    char path[720];
    char tmp[740];
    lr_buf b;
    int rc;

    if (book_id <= 0) {
        return -1;
    }
    snprintf(dir, sizeof(dir), "%s/books/%d", lr_data_path("cache"), book_id);
    if (lr_mkdir_p(dir) != 0) {
        return -1;
    }
    off_manifest_path(book_id, path, sizeof(path));
    lr_buf_init(&b);
    lr_buf_addf(&b, "{\"book_id\":%d,\"state\":%d,\"title\":", book_id,
                m->state);
    lr_json_escape(&b, m->title);
    lr_buf_adds(&b, ",\"author\":");
    lr_json_escape(&b, m->author);
    lr_buf_adds(&b, ",\"cover\":");
    lr_json_escape(&b, m->cover);
    lr_buf_adds(&b, ",\"format\":");
    lr_json_escape(&b, m->format);
    lr_buf_addf(&b,
                ",\"start_chapter\":%d,\"chapters_total\":%d,"
                "\"chapters_done\":%d,\"images_done\":%d,"
                "\"images_failed\":%d,\"err\":",
                m->start_chapter, m->chapters_total, m->chapters_done,
                m->images_done, m->images_failed);
    lr_json_escape(&b, m->err);
    lr_buf_adds(&b, "}\n");
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    rc = lr_write_file(tmp, b.p, b.len);
    if (rc == 0) {
        if (rename(tmp, path) != 0) {
            remove(path);
            rc = rename(tmp, path) == 0 ? 0 : -1;
        }
    }
    if (rc != 0) {
        remove(tmp);
    }
    lr_buf_free(&b);
    return rc;
}

static int off_manifest_read(int book_id, off_manifest *m)
{
    char path[720];
    char *text;
    size_t n = 0;
    lr_json *v;
    int id;

    memset(m, 0, sizeof(*m));
    off_manifest_path(book_id, path, sizeof(path));
    text = lr_read_file(path, &n);
    if (!text) {
        return -1;
    }
    v = lr_json_parse(text, n);
    free(text);
    if (!v) {
        return -1;
    }
    id = (int)lr_json_obj_int(v, "book_id", 0);
    if (id <= 0) {
        id = book_id;
    }
    m->book_id = id;
    m->state = (int)lr_json_obj_int(v, "state", LR_OFF_CACHE_PARTIAL);
    off_copy(m->title, sizeof(m->title), lr_json_obj_string(v, "title", ""));
    off_copy(m->author, sizeof(m->author),
             lr_json_obj_string(v, "author", ""));
    off_copy(m->cover, sizeof(m->cover), lr_json_obj_string(v, "cover", ""));
    off_copy(m->format, sizeof(m->format),
             lr_json_obj_string(v, "format", ""));
    m->start_chapter = (int)lr_json_obj_int(v, "start_chapter", 0);
    if (m->start_chapter < 0) {
        m->start_chapter = 0;
    }
    m->chapters_total = (int)lr_json_obj_int(v, "chapters_total", 0);
    m->chapters_done = (int)lr_json_obj_int(v, "chapters_done", 0);
    m->images_done = (int)lr_json_obj_int(v, "images_done", 0);
    m->images_failed = (int)lr_json_obj_int(v, "images_failed", 0);
    off_copy(m->err, sizeof(m->err), lr_json_obj_string(v, "err", ""));
    lr_json_free(v);
    return 0;
}

int lr_image_server_path(int book_id, const char *src, char *out, size_t cap)
{
    lr_buf enc;

    if (!out || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (!src || !src[0]) {
        return 0;
    }
    if (strncmp(src, "http://", 7) == 0 || strncmp(src, "https://", 8) == 0) {
        return 0;
    }
    if (src[0] == '/') {
        snprintf(out, cap, "%s", src);
        return out[0] ? 1 : 0;
    }
    while (src[0] == '.' && src[1] == '/') {
        src += 2;
    }
    lr_buf_init(&enc);
    lr_url_encode(&enc, src);
    snprintf(out, cap, "/api/books/%d/image?path=%s", book_id,
             enc.p ? enc.p : "");
    lr_buf_free(&enc);
    return out[0] ? 1 : 0;
}

int lr_offline_get(const lr_book *book, int book_id, lr_offline_item *out)
{
    lr_dl_item dl;
    off_manifest m;
    int has;

    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->total = -1;
    if (book && book_id <= 0) {
        book_id = book->id;
    }
    out->book_id = book_id;
    if (book_id <= 0) {
        return -1;
    }
    if (book) {
        off_copy(out->title, sizeof(out->title), book->title);
        off_copy(out->author, sizeof(out->author), book->author);
        off_copy(out->cover, sizeof(out->cover), book->cover);
    }

    /* PDF download record (or book.pdf without metadata) wins: a PDF book
     * never uses the per-chapter cache. */
    if (lr_dl_get(book_id, &dl) == 0) {
        out->format = LR_OFF_FMT_PDF;
        out->pdf_state = dl.state;
        if (!out->title[0]) {
            off_copy(out->title, sizeof(out->title), dl.title);
        }
        if (!out->author[0]) {
            off_copy(out->author, sizeof(out->author), dl.author);
        }
        off_copy(out->err, sizeof(out->err), dl.err);
        out->got = dl.got;
        out->total = dl.total;
        out->bytes = lr_cache_book_size(book_id);
        out->has_cache = 1;
        out->state = (dl.state == LR_DL_DONE) ? LR_OFF_CACHE_PDF_DONE
                                              : LR_OFF_CACHE_PDF_PARTIAL;
        return 0;
    }

    if (off_manifest_read(book_id, &m) == 0) {
        lr_progress prog;
        int behind = 0;

        out->format = LR_OFF_FMT_TEXT;
        if (!out->title[0]) {
            off_copy(out->title, sizeof(out->title), m.title);
        }
        if (!out->author[0]) {
            off_copy(out->author, sizeof(out->author), m.author);
        }
        if (!out->cover[0]) {
            off_copy(out->cover, sizeof(out->cover), m.cover);
        }
        out->start_chapter = m.start_chapter;
        out->chapters_total = m.chapters_total;
        out->chapters_done = m.chapters_done;
        out->images_done = m.images_done;
        out->images_failed = m.images_failed;
        off_copy(out->err, sizeof(out->err), m.err);
        out->has_cache = lr_cache_book_has_content(book_id);
        out->bytes = out->has_cache ? lr_cache_book_size(book_id) : 0;
        /* The range is complete only for its recorded start chapter. If the
         * reader has since moved to an earlier chapter (or local progress is
         * gone, so the range would start at chapter 0), earlier chapters are
         * missing too: expose it as partial and allow caching from there. */
        if (m.state == LR_OFF_CACHE_COMPLETE && m.start_chapter > 0 &&
            (lr_cache_progress_get(book_id, &prog) != 0 ||
             prog.chapter_index < m.start_chapter)) {
            behind = 1;
        }
        if (!out->has_cache) {
            out->state = LR_OFF_CACHE_NONE;
        } else if (m.state == LR_OFF_CACHE_COMPLETE &&
                   m.chapters_total > 0 &&
                   m.chapters_done >= m.chapters_total &&
                   m.images_failed == 0 && !behind) {
            out->state = LR_OFF_CACHE_COMPLETE;
        } else {
            out->state = LR_OFF_CACHE_PARTIAL;
        }
        return 0;
    }

    /* No manifest: maybe organically cached by reading (toc + some chapters
     * + images), or just autoloaded covers (not offline content). */
    has = lr_cache_book_has_content(book_id);
    out->has_cache = has;
    out->bytes = has ? lr_cache_book_size(book_id) : 0;
    if (!has) {
        out->state = LR_OFF_CACHE_NONE;
        return 0;
    }
    {
        lr_toc toc;

        memset(&toc, 0, sizeof(toc));
        if (lr_cache_toc_get(book_id, &toc) == 0) {
            if (!out->title[0] && toc.title[0]) {
                off_copy(out->title, sizeof(out->title), toc.title);
            }
            if (off_is_pdf_format(toc.format)) {
                out->format = LR_OFF_FMT_PDF;
                out->state = LR_OFF_CACHE_NONE;
            } else {
                out->format = LR_OFF_FMT_TEXT;
                out->state = LR_OFF_CACHE_PARTIAL;
            }
            lr_api_toc_free(&toc);
        } else {
            out->format = LR_OFF_FMT_UNKNOWN;
            out->state = LR_OFF_CACHE_PARTIAL;
        }
    }
    return 0;
}

static int off_id_in(const lr_offline_item *items, int n, int id)
{
    int i;

    for (i = 0; i < n; i++) {
        if (items[i].book_id == id) {
            return 1;
        }
    }
    return 0;
}

static int off_cmp_id(const void *a, const void *b)
{
    const lr_offline_item *x = a;
    const lr_offline_item *y = b;

    return x->book_id < y->book_id ? -1 : (x->book_id > y->book_id ? 1 : 0);
}

int lr_offline_list(const lr_book *shelf, int nshelf, lr_offline_item **out)
{
    lr_offline_item *items;
    int count = 0;
    int cap;
    int i;
    int extras_start;
    char base[600];
    DIR *d;
    struct dirent *de;

    if (!out) {
        return 0;
    }
    *out = NULL;
    if (nshelf < 0) {
        nshelf = 0;
    }
    cap = nshelf + 8;
    items = lr_xmalloc((size_t)cap * sizeof(*items));
    for (i = 0; i < nshelf; i++) {
        if (shelf[i].id <= 0) {
            continue;
        }
        if (count >= cap) {
            cap *= 2;
            items = lr_xrealloc(items, (size_t)cap * sizeof(*items));
        }
        lr_offline_get(&shelf[i], shelf[i].id, &items[count]);
        count++;
    }
    extras_start = count;
    snprintf(base, sizeof(base), "%s/books", lr_data_path("cache"));
    d = opendir(base);
    if (d) {
        while ((de = readdir(d)) != NULL) {
            char *endp = NULL;
            long id = strtol(de->d_name, &endp, 10);
            lr_offline_item it;

            if (!endp || *endp || id <= 0 || id > 0x7fffffffL) {
                continue;
            }
            if (off_id_in(items, count, (int)id)) {
                continue;
            }
            lr_offline_get(NULL, (int)id, &it);
            if (it.state == LR_OFF_CACHE_NONE && !it.has_cache &&
                it.format == LR_OFF_FMT_UNKNOWN) {
                continue;
            }
            if (!it.title[0]) {
                snprintf(it.title, sizeof(it.title), "书籍 %ld", id);
            }
            if (count >= cap) {
                cap *= 2;
                items = lr_xrealloc(items, (size_t)cap * sizeof(*items));
            }
            items[count++] = it;
        }
        closedir(d);
    }
    if (count - extras_start > 1) {
        qsort(items + extras_start, (size_t)(count - extras_start),
              sizeof(*items), off_cmp_id);
    }
    *out = items;
    return count;
}

void lr_offline_list_free(lr_offline_item *items)
{
    free(items);
}

unsigned long long lr_offline_total_bytes(void)
{
    return lr_cache_total_size();
}

int lr_offline_complete_count(void)
{
    lr_offline_item *items = NULL;
    int n = lr_offline_list(NULL, 0, &items);
    int i;
    int cnt = 0;

    for (i = 0; i < n; i++) {
        if (items[i].state == LR_OFF_CACHE_COMPLETE ||
            items[i].state == LR_OFF_CACHE_PDF_DONE) {
            cnt++;
        }
    }
    free(items);
    return cnt;
}

static int off_emit(lr_offline_progress_fn cb, void *ctx,
                    const lr_offline_progress *p)
{
    if (!cb) {
        return 0;
    }
    return cb(ctx, p) ? 1 : 0;
}

static void off_progress_sync(lr_offline_progress *pr, const off_manifest *man)
{
    pr->chapters_total = man->chapters_total;
    pr->chapters_done = man->chapters_done;
    pr->images_done = man->images_done;
    pr->images_failed = man->images_failed;
    pr->item.book_id = man->book_id;
    off_copy(pr->item.title, sizeof(pr->item.title), man->title);
    off_copy(pr->item.author, sizeof(pr->item.author), man->author);
    off_copy(pr->item.cover, sizeof(pr->item.cover), man->cover);
    pr->item.start_chapter = man->start_chapter;
    pr->item.chapters_total = man->chapters_total;
    pr->item.chapters_done = man->chapters_done;
    pr->item.images_done = man->images_done;
    pr->item.images_failed = man->images_failed;
    pr->item.format = LR_OFF_FMT_TEXT;
    pr->item.state = man->state;
    pr->item.has_cache = 1;
}

int lr_offline_cache_book(lr_net *net, int book_id, const char *title,
                          const char *author, const char *cover,
                          lr_offline_progress_fn cb, void *ctx,
                          int (*stopped)(void), char *err, size_t cap)
{
    lr_toc toc;
    off_manifest man;
    lr_offline_progress pr;
    char *html = NULL;
    char *plain = NULL;
    size_t hlen = 0;
    size_t tlen = 0;
    lr_progress prog;
    int range_start = 0;
    int range_total;
    int i;
    int rc = LR_OFFLINE_ERR;

    if (err && cap) {
        err[0] = '\0';
    }
    if (book_id <= 0) {
        if (err && cap) {
            snprintf(err, cap, "无效的书籍编号");
        }
        return LR_OFFLINE_ERR;
    }
    memset(&toc, 0, sizeof(toc));
    memset(&man, 0, sizeof(man));
    memset(&pr, 0, sizeof(pr));
    man.book_id = book_id;
    man.state = LR_OFF_CACHE_PARTIAL;
    if (title) {
        off_copy(man.title, sizeof(man.title), title);
    }
    if (author) {
        off_copy(man.author, sizeof(man.author), author);
    }
    if (cover) {
        off_copy(man.cover, sizeof(man.cover), cover);
    }

    if (lr_cache_toc_get(book_id, &toc) != 0) {
        if (!net) {
            if (err && cap) {
                snprintf(err, cap, "未连接服务器");
            }
            return LR_OFFLINE_ERR;
        }
        if (lr_api_toc(net, book_id, &toc, err, cap) != 0) {
            lr_log("offline: toc for %d failed: %s", book_id,
                   (err && cap) ? err : "?");
            return LR_OFFLINE_ERR;
        }
        if (lr_cache_toc_put(book_id, &toc) != 0) {
            lr_log("offline: could not cache toc for %d", book_id);
        }
    }
    if (off_is_pdf_format(toc.format)) {
        lr_api_toc_free(&toc);
        lr_log("offline: book %d is a PDF; use the download flow", book_id);
        return LR_OFFLINE_IS_PDF;
    }
    if (toc.count <= 0) {
        lr_api_toc_free(&toc);
        if (err && cap) {
            snprintf(err, cap, "目录为空");
        }
        return LR_OFFLINE_ERR;
    }
    if (!man.title[0] && toc.title[0]) {
        off_copy(man.title, sizeof(man.title), toc.title);
    }
    {
        off_manifest old;

        if (off_manifest_read(book_id, &old) == 0) {
            if (!man.title[0] && old.title[0]) {
                off_copy(man.title, sizeof(man.title), old.title);
            }
            if (!man.author[0] && old.author[0]) {
                off_copy(man.author, sizeof(man.author), old.author);
            }
            if (!man.cover[0] && old.cover[0]) {
                off_copy(man.cover, sizeof(man.cover), old.cover);
            }
        }
    }
    off_copy(man.format, sizeof(man.format), toc.format);
    /* Start from where this device is currently reading; earlier chapters do
     * not need to be cached. Without local progress keep the old chapter-0
     * behaviour. Always derive the range freshly so resuming after reading
     * ahead naturally skips the no-longer-needed earlier chapters. */
    if (lr_cache_progress_get(book_id, &prog) == 0) {
        range_start = prog.chapter_index;
        if (range_start < 0) {
            range_start = 0;
        }
        if (range_start >= toc.count) {
            range_start = toc.count - 1;
        }
    }
    range_total = toc.count - range_start;
    man.start_chapter = range_start;
    man.chapters_total = range_total;
    man.chapters_done = 0;
    man.images_done = 0;
    man.images_failed = 0;
    man.err[0] = '\0';
    off_manifest_save(book_id, &man);
    off_progress_sync(&pr, &man);
    pr.item.err[0] = '\0';
    snprintf(pr.stage, sizeof(pr.stage), "%s", "准备缓存");
    if (off_emit(cb, ctx, &pr)) {
        if (err && cap) {
            snprintf(err, cap, "已取消");
        }
        lr_api_toc_free(&toc);
        return LR_OFFLINE_CANCELLED;
    }
    lr_log("offline: caching book %d \"%s\" chapters %d..%d (%d chapters)",
           book_id, man.title, range_start + 1, toc.count, range_total);

    for (i = range_start; i < toc.count; i++) {
        int done = i - range_start + 1;
        size_t pos;

        if (stopped && stopped()) {
            snprintf(pr.stage, sizeof(pr.stage), "%s", "已中断");
            if (err && cap) {
                snprintf(err, cap, "已中断，可再次点按继续");
            }
            rc = LR_OFFLINE_CANCELLED;
            goto save_partial;
        }
        html = NULL;
        hlen = 0;
        if (lr_cache_chapter_get(book_id, i, &html, &hlen) != 0) {
            const char *href = "";
            long start = 0;
            long end = -1;
            int use_href = strcmp(toc.format, "epub") == 0 &&
                           toc.items[i].href[0] != '\0';

            if (use_href) {
                href = toc.items[i].href;
            } else {
                start = toc.items[i].line;
                if (i + 1 < toc.count) {
                    end = toc.items[i + 1].line;
                } else if (toc.total_lines > 0) {
                    end = toc.total_lines;
                }
            }
            if (!net) {
                if (err && cap) {
                    snprintf(err, cap, "未连接服务器");
                }
                rc = LR_OFFLINE_ERR;
                goto save_partial;
            }
            snprintf(pr.stage, sizeof(pr.stage), "正在获取第 %d / %d 章",
                     done, range_total);
            if (off_emit(cb, ctx, &pr)) {
                if (err && cap) {
                    snprintf(err, cap, "已取消");
                }
                rc = LR_OFFLINE_CANCELLED;
                goto save_partial;
            }
            if (err && cap) {
                err[0] = '\0';
            }
            if (lr_api_chapter(net, book_id, i, href, start, end, &html,
                               &hlen, err, cap) != 0) {
                lr_log("offline: chapter %d/%d (index %d) failed: %s", done,
                       range_total, i, (err && cap) ? err : "?");
                rc = LR_OFFLINE_ERR;
                goto save_partial;
            }
            if (lr_cache_chapter_put(book_id, i, html, hlen) != 0) {
                if (err && cap) {
                    snprintf(err, cap, "写入缓存失败（空间不足？）");
                }
                free(html);
                html = NULL;
                rc = LR_OFFLINE_ERR;
                goto save_partial;
            }
        }
        plain = lr_html_to_text(html, hlen, &tlen);
        free(html);
        html = NULL;
        if (plain && tlen > 0) {
            pos = 0;
            while (pos < tlen) {
                size_t le = pos;
                size_t m;

                while (le < tlen && plain[le] != '\n') {
                    le++;
                }
                if (le > pos && plain[pos] == LR_IMG_MARK) {
                    m = pos + 1;
                    while (m < le && plain[m] != LR_IMG_END) {
                        m++;
                    }
                    if (m < le && m > pos + 1) {
                        char src[LR_IMG_SRC];
                        char path[LR_IMG_SRC * 3 + 64];
                        char name[48];
                        size_t sn = m - (pos + 1);

                        if (sn >= sizeof(src)) {
                            sn = sizeof(src) - 1;
                        }
                        memcpy(src, plain + pos + 1, sn);
                        src[sn] = '\0';
                        if (lr_image_server_path(book_id, src, path,
                                                 sizeof(path))) {
                            lr_image_cache_name(src, name, sizeof(name));
                            if (lr_cache_blob_exists(book_id, name)) {
                                pr.images_done++;
                            } else {
                                char *data = NULL;
                                size_t dlen = 0;
                                char ierr[200];

                                if (stopped && stopped()) {
                                    if (err && cap) {
                                        snprintf(err, cap,
                                                 "已中断，可再次点按继续");
                                    }
                                    free(plain);
                                    plain = NULL;
                                    rc = LR_OFFLINE_CANCELLED;
                                    goto save_partial;
                                }
                                snprintf(pr.stage, sizeof(pr.stage),
                                         "第 %d 章 插图", i + 1);
                                if (off_emit(cb, ctx, &pr)) {
                                    if (err && cap) {
                                        snprintf(err, cap, "已取消");
                                    }
                                    free(plain);
                                    plain = NULL;
                                    rc = LR_OFFLINE_CANCELLED;
                                    goto save_partial;
                                }
                                if (!net) {
                                    if (err && cap) {
                                        snprintf(err, cap, "未连接服务器");
                                    }
                                    free(plain);
                                    plain = NULL;
                                    rc = LR_OFFLINE_ERR;
                                    goto save_partial;
                                }
                                ierr[0] = '\0';
                                if (lr_api_fetch_binary(net, path, &data,
                                                        &dlen, ierr,
                                                        sizeof(ierr)) != 0) {
                                    pr.images_failed++;
                                    if (!man.err[0]) {
                                        snprintf(man.err, sizeof(man.err),
                                                 "图片下载失败：%s", ierr);
                                    }
                                    lr_log("offline: image %s failed: %s",
                                           path, ierr);
                                } else {
                                    if (lr_cache_blob_put(book_id, name, data,
                                                          dlen) != 0) {
                                        free(data);
                                        if (err && cap) {
                                            snprintf(err, cap,
                                                     "写入缓存失败（空间不足？）");
                                        }
                                        free(plain);
                                        plain = NULL;
                                        rc = LR_OFFLINE_ERR;
                                        goto save_partial;
                                    }
                                    free(data);
                                    pr.images_done++;
                                }
                            }
                        }
                    }
                }
                pos = (le < tlen) ? le + 1 : tlen;
            }
            free(plain);
            plain = NULL;
        }
        man.chapters_done = done;
        man.images_done = pr.images_done;
        man.images_failed = pr.images_failed;
        off_manifest_save(book_id, &man);
        off_progress_sync(&pr, &man);
        snprintf(pr.stage, sizeof(pr.stage), "已完成第 %d / %d 章", done,
                 range_total);
        if (off_emit(cb, ctx, &pr)) {
            if (err && cap) {
                snprintf(err, cap, "已取消");
            }
            rc = LR_OFFLINE_CANCELLED;
            goto save_partial;
        }
    }

    /* Best effort extras: cover, bookmarks and notes. Failures here never
     * turn a fully cached book into a partial one. */
    if (net && man.cover[0] && !lr_cache_blob_exists(book_id, "cover.img")) {
        char covpath[420];
        char *data = NULL;
        size_t dlen = 0;
        char ierr[200];

        lr_api_cover_path(book_id, man.cover, covpath, sizeof(covpath));
        if (covpath[0] &&
            lr_api_fetch_binary(net, covpath, &data, &dlen, ierr,
                                sizeof(ierr)) == 0) {
            lr_cache_blob_put(book_id, "cover.img", data, dlen);
        }
        free(data);
    }
    if (net) {
        lr_bookmark *bms = NULL;
        int nbm = 0;
        char ierr[200];

        if (lr_api_bookmarks(net, book_id, &bms, &nbm, ierr,
                             sizeof(ierr)) == 0) {
            lr_cache_bookmarks_put(book_id, bms, nbm);
        }
        if (bms) {
            lr_api_bookmarks_free(bms);
        }
    }
    if (net) {
        lr_note *notes = NULL;
        int nn = 0;
        char ierr[200];

        if (lr_api_notes(net, book_id, &notes, &nn, ierr, sizeof(ierr)) ==
            0) {
            lr_cache_notes_put(book_id, notes, nn);
        }
        if (notes) {
            lr_api_notes_free(notes);
        }
    }

    man.chapters_done = range_total;
    man.images_done = pr.images_done;
    man.images_failed = pr.images_failed;
    if (pr.images_failed > 0) {
        man.state = LR_OFF_CACHE_PARTIAL;
        snprintf(man.err, sizeof(man.err), "%d 张图片下载失败",
                 pr.images_failed);
        off_manifest_save(book_id, &man);
        if (err && cap) {
            snprintf(err, cap, "%d 张图片下载失败", pr.images_failed);
        }
        lr_log("offline: book %d partial from chapter %d (%d chapters, "
               "%d images, %d failed)",
               book_id, range_start + 1, range_total, pr.images_done,
               pr.images_failed);
        lr_api_toc_free(&toc);
        return LR_OFFLINE_PARTIAL;
    }
    man.state = LR_OFF_CACHE_COMPLETE;
    man.err[0] = '\0';
    off_manifest_save(book_id, &man);
    lr_log("offline: book %d complete from chapter %d (%d chapters, %d images)",
           book_id, range_start + 1, range_total, pr.images_done);
    lr_api_toc_free(&toc);
    return LR_OFFLINE_OK;

save_partial:
    free(html);
    free(plain);
    man.chapters_done = pr.chapters_done;
    man.images_done = pr.images_done;
    man.images_failed = pr.images_failed;
    man.state = LR_OFF_CACHE_PARTIAL;
    if (rc == LR_OFFLINE_CANCELLED) {
        /* keep an earlier image failure summary if any */
        if (pr.images_failed > 0 && !man.err[0]) {
            snprintf(man.err, sizeof(man.err), "%d 张图片下载失败",
                     pr.images_failed);
        }
    } else if (err && cap && err[0]) {
        off_copy(man.err, sizeof(man.err), err);
    }
    off_manifest_save(book_id, &man);
    lr_log("offline: book %d stopped (%s) from chapter %d, %d/%d chapters, "
           "%d images",
           book_id, (err && cap && err[0]) ? err : "partial",
           range_start + 1, pr.chapters_done, man.chapters_total,
           pr.images_done);
    lr_api_toc_free(&toc);
    return rc;
}
