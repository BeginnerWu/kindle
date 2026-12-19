/*
 * download.c — PDF download queue on top of lr_http_download().
 *
 * Everything is best-effort and synchronous: the UI drives one transfer at a
 * time and redraws from the progress callback. Metadata is rewritten through
 * a .tmp file so an interrupted write cannot truncate the queue entry.
 */
#include "download.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

#include "json.h"
#include "power.h"

static int dl_book_file(int book_id, const char *name, char *out, size_t cap,
                        int make_dir)
{
    char dir[600];

    if (book_id <= 0 || !name || !name[0]) {
        return -1;
    }
    snprintf(dir, sizeof(dir), "%s/books/%d", lr_data_path("cache"), book_id);
    if (make_dir && lr_mkdir_p(dir) != 0) {
        return -1;
    }
    snprintf(out, cap, "%s/%s", dir, name);
    return 0;
}

int lr_dl_pdf_path(int book_id, char *out, size_t cap)
{
    return dl_book_file(book_id, "book.pdf", out, cap, 0);
}

int lr_dl_part_path(int book_id, char *out, size_t cap)
{
    return dl_book_file(book_id, "book.pdf.part", out, cap, 0);
}

int lr_dl_meta_path(int book_id, char *out, size_t cap)
{
    return dl_book_file(book_id, "pdf.json", out, cap, 0);
}

static long file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return -1;
    }
    return (long)st.st_size;
}

int lr_dl_has_pdf(int book_id, long *size)
{
    char path[700];
    long n;

    if (lr_dl_pdf_path(book_id, path, sizeof(path)) != 0) {
        return 0;
    }
    n = file_size(path);
    if (n <= 0) {
        return 0;
    }
    if (size) {
        *size = n;
    }
    return 1;
}

static void copy_str(char *dst, size_t cap, const char *src)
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

static void dl_refresh(lr_dl_item *it)
{
    char path[700];
    long n;

    if (!it || it->book_id <= 0) {
        return;
    }
    if (lr_dl_pdf_path(it->book_id, path, sizeof(path)) == 0 &&
        (n = file_size(path)) > 0) {
        it->state = LR_DL_DONE;
        it->got = n;
        if (it->total < n) {
            it->total = n;
        }
        it->err[0] = '\0';
        return;
    }
    if (it->state == LR_DL_DONE) {
        /* The finished file vanished (deleted over USB, cache cleared). */
        it->state = LR_DL_QUEUED;
    }
    it->got = 0;
    if (lr_dl_part_path(it->book_id, path, sizeof(path)) == 0 &&
        (n = file_size(path)) > 0) {
        it->got = n;
        if (it->state != LR_DL_FAILED) {
            it->state = LR_DL_PARTIAL;
        }
    } else if (it->state == LR_DL_PARTIAL) {
        it->state = LR_DL_QUEUED;
    }
}

static int dl_meta_save(const lr_dl_item *it)
{
    char path[700];
    char tmp[720];
    lr_buf b;
    int rc;

    if (!it || lr_dl_meta_path(it->book_id, path, sizeof(path)) != 0) {
        return -1;
    }
    /* Make sure the directory exists before writing the record. */
    {
        char probe[700];

        if (dl_book_file(it->book_id, "pdf.json", probe, sizeof(probe), 1) !=
            0) {
            return -1;
        }
    }
    lr_buf_init(&b);
    lr_buf_addf(&b, "{\"book_id\":%d,\"title\":", it->book_id);
    lr_json_escape(&b, it->title);
    lr_buf_adds(&b, ",\"author\":");
    lr_json_escape(&b, it->author);
    lr_buf_addf(&b, ",\"total\":%ld,\"state\":%d,\"err\":", it->total,
                it->state);
    lr_json_escape(&b, it->err);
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

static int dl_meta_read(const char *path, lr_dl_item *out)
{
    char *text;
    size_t n = 0;
    lr_json *v;
    int id;

    text = lr_read_file(path, &n);
    if (!text) {
        return -1;
    }
    v = lr_json_parse(text, n);
    free(text);
    if (!v) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    id = (int)lr_json_obj_int(v, "book_id", 0);
    out->book_id = id;
    copy_str(out->title, sizeof(out->title),
             lr_json_obj_string(v, "title", ""));
    copy_str(out->author, sizeof(out->author),
             lr_json_obj_string(v, "author", ""));
    out->total = (long)lr_json_obj_int(v, "total", -1);
    out->state = (int)lr_json_obj_int(v, "state", LR_DL_QUEUED);
    copy_str(out->err, sizeof(out->err), lr_json_obj_string(v, "err", ""));
    lr_json_free(v);
    if (out->book_id <= 0) {
        return -1;
    }
    return 0;
}

int lr_dl_get(int book_id, lr_dl_item *out)
{
    char path[700];
    long n;
    struct stat st;

    if (!out || lr_dl_meta_path(book_id, path, sizeof(path)) != 0) {
        return -1;
    }
    if (dl_meta_read(path, out) == 0) {
        out->book_id = book_id;
        dl_refresh(out);
        return 0;
    }
    /* A book.pdf without metadata still counts as a finished download. */
    if (lr_dl_has_pdf(book_id, &n)) {
        memset(out, 0, sizeof(*out));
        out->book_id = book_id;
        snprintf(out->title, sizeof(out->title), "书籍 %d", book_id);
        out->total = n;
        out->state = LR_DL_PARTIAL; /* refreshed below */
        dl_refresh(out);
        return 0;
    }
    (void)st;
    return -1;
}

int lr_dl_queue_add(int book_id, const char *title, const char *author)
{
    lr_dl_item it;
    int had = lr_dl_get(book_id, &it) == 0;

    if (!had) {
        memset(&it, 0, sizeof(it));
        it.book_id = book_id;
        it.total = -1;
        it.state = LR_DL_QUEUED;
    }
    if (title && title[0]) {
        copy_str(it.title, sizeof(it.title), title);
    } else if (!it.title[0]) {
        snprintf(it.title, sizeof(it.title), "书籍 %d", book_id);
    }
    if (author && author[0]) {
        copy_str(it.author, sizeof(it.author), author);
    }
    if (it.state != LR_DL_DONE && it.state != LR_DL_PARTIAL) {
        it.state = LR_DL_QUEUED;
        it.got = 0;
        it.err[0] = '\0';
    }
    if (it.state == LR_DL_PARTIAL) {
        it.err[0] = '\0';
    }
    if (dl_meta_save(&it) != 0) {
        return -1;
    }
    lr_log("dl: queued book %d \"%s\" state=%d", book_id, it.title, it.state);
    return 0;
}

static int cmp_id(const void *a, const void *b)
{
    const lr_dl_item *x = a;
    const lr_dl_item *y = b;

    return x->book_id < y->book_id ? -1 : (x->book_id > y->book_id ? 1 : 0);
}

int lr_dl_list(lr_dl_item **out)
{
    char base[600];
    DIR *d;
    struct dirent *de;
    lr_dl_item *items = NULL;
    int count = 0;
    int cap = 0;

    if (!out) {
        return 0;
    }
    *out = NULL;
    snprintf(base, sizeof(base), "%s/books", lr_data_path("cache"));
    d = opendir(base);
    if (!d) {
        return 0;
    }
    while ((de = readdir(d)) != NULL) {
        char *endp = NULL;
        long id = strtol(de->d_name, &endp, 10);
        char path[700];
        lr_dl_item it;

        if (!endp || *endp || id <= 0 || id > 0x7fffffffL) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s/pdf.json", base, de->d_name);
        if (dl_meta_read(path, &it) != 0) {
            char pdf[700];
            long n;

            snprintf(pdf, sizeof(pdf), "%s/%s/book.pdf", base, de->d_name);
            n = file_size(pdf);
            if (n <= 0) {
                continue;
            }
            memset(&it, 0, sizeof(it));
            it.book_id = (int)id;
            snprintf(it.title, sizeof(it.title), "书籍 %ld", id);
            it.total = n;
            it.state = LR_DL_QUEUED;
        }
        it.book_id = (int)id;
        dl_refresh(&it);
        if (count >= cap) {
            int ncap = cap ? cap * 2 : 8;

            items = lr_xrealloc(items, (size_t)ncap * sizeof(*items));
            cap = ncap;
        }
        items[count++] = it;
    }
    closedir(d);
    if (count > 1) {
        qsort(items, (size_t)count, sizeof(*items), cmp_id);
    }
    *out = items;
    return count;
}

int lr_dl_remove(int book_id)
{
    char path[700];

    if (lr_dl_pdf_path(book_id, path, sizeof(path)) == 0) {
        remove(path);
    }
    if (lr_dl_part_path(book_id, path, sizeof(path)) == 0) {
        remove(path);
    }
    if (lr_dl_meta_path(book_id, path, sizeof(path)) == 0) {
        remove(path);
    }
    lr_log("dl: removed download for book %d", book_id);
    return 0;
}

typedef struct {
    lr_dl_item *item;
    lr_dl_progress_fn cb;
    void *ctx;
    int (*stopped)(void *);
    void *sctx;
} dl_cb_ctx;

static int dl_net_cb(void *vctx, long got, long total)
{
    dl_cb_ctx *c = vctx;
    lr_dl_item *it = c->item;

    it->got = got;
    if (total > 0) {
        it->total = total;
    }
    /* A download the user is watching counts as activity, but the physical
     * power button and a closed cover still reach the sleep manager. */
    lr_power_activity();
    lr_power_idle_tick();
    if (c->stopped && c->stopped(c->sctx)) {
        return 1;
    }
    if (c->cb && c->cb(c->ctx, it) != 0) {
        return 1;
    }
    return 0;
}

int lr_dl_fetch_one(lr_net *net, int book_id, lr_dl_progress_fn cb, void *ctx,
                    int (*stopped)(void *), void *sctx, char *err,
                    size_t cap)
{
    lr_dl_item it;
    char part[700];
    char pdf[700];
    char path[96];
    long written = 0;
    long total = -1;
    int rc;
    dl_cb_ctx dc;

    if (!net) {
        snprintf(err, cap, "未连接服务器");
        return -1;
    }
    if (lr_dl_get(book_id, &it) != 0) {
        snprintf(err, cap, "下载记录不存在");
        return -1;
    }
    if (it.state == LR_DL_DONE) {
        return 0;
    }
    if (lr_dl_part_path(book_id, part, sizeof(part)) != 0 ||
        lr_dl_pdf_path(book_id, pdf, sizeof(pdf)) != 0) {
        snprintf(err, cap, "无效的书籍编号");
        return -1;
    }
    {
        char dirprobe[700];

        if (dl_book_file(book_id, "pdf.json", dirprobe, sizeof(dirprobe), 1) !=
            0) {
            snprintf(err, cap, "无法创建下载目录");
            return -1;
        }
    }
    it.got = file_size(part);
    if (it.got < 0) {
        it.got = 0;
    }
    it.state = LR_DL_PARTIAL;
    it.err[0] = '\0';
    dl_meta_save(&it);

    dc.item = &it;
    dc.cb = cb;
    dc.ctx = ctx;
    dc.stopped = stopped;
    dc.sctx = sctx;
    dc.item->total = it.total;
    if (stopped && stopped(sctx)) {
        return 1;
    }
    if (cb && cb(ctx, &it) != 0) {
        it.state = LR_DL_PARTIAL;
        dl_meta_save(&it);
        return 1;
    }

    snprintf(path, sizeof(path), "/api/books/%d/pdf_stream", book_id);
    err[0] = '\0';
    rc = lr_http_download(net, path, it.got, part, &written, &total,
                          dl_net_cb, &dc, err, cap);
    if (written > 0 || rc == 0) {
        it.got = written;
    }
    if (total > 0) {
        it.total = total;
    }
    if (rc == 0) {
        remove(pdf);
        if (rename(part, pdf) != 0) {
            snprintf(err, cap, "保存 PDF 失败: %s", strerror(errno));
            it.state = LR_DL_FAILED;
            copy_str(it.err, sizeof(it.err), err);
            dl_meta_save(&it);
            return -1;
        }
        it.state = LR_DL_DONE;
        it.total = it.got;
        it.err[0] = '\0';
        dl_meta_save(&it);
        lr_log("dl: book %d complete %ld bytes", book_id, it.got);
        return 0;
    }
    if (rc == 1) {
        it.state = LR_DL_PARTIAL;
        if (!err[0]) {
            snprintf(err, cap, "已取消");
        }
        dl_meta_save(&it);
        lr_log("dl: book %d paused at %ld/%ld", book_id, it.got, it.total);
        return 1;
    }
    if (!err[0]) {
        snprintf(err, cap, "下载失败");
    }
    it.state = LR_DL_FAILED;
    copy_str(it.err, sizeof(it.err), err);
    dl_meta_save(&it);
    lr_log("dl: book %d failed at %ld/%ld: %s", book_id, it.got, it.total,
           err);
    return -1;
}

unsigned long long lr_dl_total_size(void)
{
    lr_dl_item *items = NULL;
    int n = lr_dl_list(&items);
    int i;
    unsigned long long sum = 0;

    for (i = 0; i < n; i++) {
        if (items[i].state == LR_DL_DONE && items[i].got > 0) {
            sum += (unsigned long long)items[i].got;
        }
    }
    free(items);
    return sum;
}
