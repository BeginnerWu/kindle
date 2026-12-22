#include "cache.h"

#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "json.h"

static void copy_utf8(char *dst, size_t cap, const char *src)
{
    size_t n;

    if (cap == 0) {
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

static void write_atomic_cleanup(const char *tmp, const char *path)
{
    remove(tmp);
    (void)path;
}

/* Write to <path>.tmp then rename over <path>: a power cut mid-write leaves
 * the previous good copy in place instead of a truncated JSON file. */
static int write_atomic(const char *path, const void *data, size_t len)
{
    char tmp[640];
    int rc;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    rc = lr_write_file(tmp, data, len);
    if (rc == 0) {
        if (rename(tmp, path) != 0) {
            /* Some FAT layers refuse to replace through rename. */
            remove(path);
            rc = rename(tmp, path) == 0 ? 0 : -1;
        }
    }
    if (rc != 0) {
        write_atomic_cleanup(tmp, path);
    }
    return rc;
}

static int book_file(int book_id, const char *name, char *out, size_t cap,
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

/* ---- chapters ---------------------------------------------------------- */

int lr_cache_chapter_get(int book_id, int chapter, char **html, size_t *len)
{
    char name[32];
    char path[700];
    char *data;
    size_t n = 0;

    if (html) {
        *html = NULL;
    }
    if (len) {
        *len = 0;
    }
    if (chapter < 0) {
        return -1;
    }
    snprintf(name, sizeof(name), "ch%d.html", chapter);
    if (book_file(book_id, name, path, sizeof(path), 0) != 0) {
        return -1;
    }
    data = lr_read_file(path, &n);
    if (!data || n == 0) {
        free(data);
        return -1;
    }
    if (html) {
        *html = data;
    } else {
        free(data);
    }
    if (len) {
        *len = n;
    }
    return 0;
}

int lr_cache_chapter_put(int book_id, int chapter, const char *html, size_t len)
{
    char name[32];
    char path[700];

    if (chapter < 0 || !html || len == 0) {
        return -1;
    }
    snprintf(name, sizeof(name), "ch%d.html", chapter);
    if (book_file(book_id, name, path, sizeof(path), 1) != 0) {
        return -1;
    }
    return write_atomic(path, html, len);
}

/* ---- binary blobs (covers, illustrations) ------------------------------ */

/* Names are generated here, never taken from a server path, so a short
 * whitelist keeps "../" and drive letters out of the cache directory. */
static int blob_name_ok(const char *name)
{
    const char *p;

    if (!name || !name[0] || strlen(name) > 96) {
        return 0;
    }
    for (p = name; *p; p++) {
        char ch = *p;

        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-') {
            continue;
        }
        return 0;
    }
    return strstr(name, "..") == NULL;
}

int lr_cache_blob_get(int book_id, const char *name, char **data, size_t *len)
{
    char path[700];
    char *buf;
    size_t n = 0;

    if (data) {
        *data = NULL;
    }
    if (len) {
        *len = 0;
    }
    if (!blob_name_ok(name)) {
        return -1;
    }
    if (book_file(book_id, name, path, sizeof(path), 0) != 0) {
        return -1;
    }
    buf = lr_read_file(path, &n);
    if (!buf || n == 0) {
        free(buf);
        return -1;
    }
    if (data) {
        *data = buf;
    } else {
        free(buf);
    }
    if (len) {
        *len = n;
    }
    return 0;
}

int lr_cache_blob_put(int book_id, const char *name, const void *data,
                      size_t len)
{
    char path[700];

    if (!blob_name_ok(name) || !data || len == 0) {
        return -1;
    }
    if (book_file(book_id, name, path, sizeof(path), 1) != 0) {
        return -1;
    }
    return write_atomic(path, data, len);
}

/* ---- table of contents ------------------------------------------------- */

/* PDF TOCs may legitimately be empty; the format alone tells the reader to
 * use the PDF page count instead. */
static int cache_toc_is_pdf(const char *fmt)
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

int lr_cache_toc_put(int book_id, const lr_toc *toc)
{
    lr_buf b;
    char path[700];
    int i;
    int rc;

    if (!toc || (toc->count <= 0 && !cache_toc_is_pdf(toc->format))) {
        return -1;
    }
    lr_buf_init(&b);
    lr_buf_adds(&b, "{\"title\":");
    lr_json_escape(&b, toc->title);
    lr_buf_adds(&b, ",\"format\":");
    lr_json_escape(&b, toc->format);
    lr_buf_addf(&b, ",\"total_lines\":%ld,\"items\":[", toc->total_lines);
    for (i = 0; i < toc->count; i++) {
        const lr_toc_item *it = &toc->items[i];

        if (i) {
            lr_buf_addc(&b, ',');
        }
        lr_buf_adds(&b, "{\"title\":");
        lr_json_escape(&b, it->title);
        lr_buf_adds(&b, ",\"href\":");
        lr_json_escape(&b, it->href);
        lr_buf_addf(&b, ",\"line\":%ld}", it->line);
    }
    lr_buf_adds(&b, "]}");
    rc = book_file(book_id, "toc.json", path, sizeof(path), 1) == 0
             ? write_atomic(path, b.p, b.len)
             : -1;
    lr_buf_free(&b);
    return rc;
}

int lr_cache_toc_get(int book_id, lr_toc *out)
{
    char path[700];
    char *text;
    size_t n = 0;
    lr_json *v;
    const lr_json *arr;
    size_t cnt;
    size_t i;
    lr_toc toc;

    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (book_file(book_id, "toc.json", path, sizeof(path), 0) != 0) {
        return -1;
    }
    text = lr_read_file(path, &n);
    if (!text) {
        return -1;
    }
    v = lr_json_parse(text, n);
    free(text);
    if (!v) {
        return -1;
    }
    memset(&toc, 0, sizeof(toc));
    copy_utf8(toc.title, sizeof(toc.title),
              lr_json_obj_string(v, "title", ""));
    copy_utf8(toc.format, sizeof(toc.format),
              lr_json_obj_string(v, "format", ""));
    toc.total_lines = lr_json_obj_int(v, "total_lines", 0);
    arr = lr_json_get(v, "items");
    if (!arr || lr_json_typeof(arr) != LR_JSON_ARRAY) {
        lr_json_free(v);
        return -1;
    }
    cnt = lr_json_count(arr);
    if (cnt > LR_TOC_MAX) {
        cnt = LR_TOC_MAX;
    }
    if (cnt > 0) {
        toc.items = lr_xmalloc(cnt * sizeof(*toc.items));
        for (i = 0; i < cnt; i++) {
            const lr_json *e = lr_json_at(arr, i);
            lr_toc_item *it = &toc.items[i];

            memset(it, 0, sizeof(*it));
            copy_utf8(it->title, sizeof(it->title),
                      lr_json_obj_string(e, "title", ""));
            copy_utf8(it->href, sizeof(it->href),
                      lr_json_obj_string(e, "href", ""));
            it->line = lr_json_obj_int(e, "line", 0);
        }
        toc.count = (int)cnt;
    }
    lr_json_free(v);
    if (toc.count <= 0 && !cache_toc_is_pdf(toc.format)) {
        free(toc.items);
        return -1;
    }
    *out = toc;
    return 0;
}

/* ---- bookshelf --------------------------------------------------------- */

static long long cache_epoch_ms(const lr_json *v, const char *key)
{
    double d = lr_json_obj_number(v, key, 0);

    if (!(d > 0)) {
        return 0;
    }
    if (d > 9000000000000000.0) {
        d = 9000000000000000.0;
    }
    return (long long)d;
}

int lr_cache_shelf_put(const lr_book *books, int count)
{
    lr_buf b;
    char path[700];
    int i;
    int rc;

    if (!books || count <= 0) {
        return -1;
    }
    lr_buf_init(&b);
    lr_buf_addc(&b, '[');
    for (i = 0; i < count; i++) {
        const lr_book *bk = &books[i];

        if (i) {
            lr_buf_addc(&b, ',');
        }
        lr_buf_addf(&b, "{\"id\":%d,\"title\":", bk->id);
        lr_json_escape(&b, bk->title);
        lr_buf_adds(&b, ",\"author\":");
        lr_json_escape(&b, bk->author);
        lr_buf_adds(&b, ",\"cover\":");
        lr_json_escape(&b, bk->cover);
        lr_buf_adds(&b, ",\"chapter_title\":");
        lr_json_escape(&b, bk->chapter_title);
        lr_buf_addf(&b,
                    ",\"chapter_index\":%d,\"progress_percent\":%.4f,"
                    "\"last_read\":%lld,\"mtime\":%ld,\"total_lines\":%ld,"
                    "\"in_bookshelf\":%d,\"bookshelf_folder_id\":%d}",
                    bk->chapter_index, bk->progress_percent,
                    (long long)bk->last_read, bk->mtime, bk->total_lines,
                    bk->in_bookshelf, bk->bookshelf_folder_id);
    }
    lr_buf_addc(&b, ']');
    snprintf(path, sizeof(path), "%s/shelf.json", lr_data_path("cache"));
    rc = lr_mkdir_p(lr_data_path("cache")) == 0
             ? write_atomic(path, b.p, b.len)
             : -1;
    lr_buf_free(&b);
    return rc;
}

int lr_cache_shelf_get(lr_book **out, int *count)
{
    char path[700];
    char *text;
    size_t n = 0;
    lr_json *v;
    size_t total;
    size_t i;
    lr_book *books;

    if (out) {
        *out = NULL;
    }
    if (count) {
        *count = 0;
    }
    if (!out || !count) {
        return -1;
    }
    snprintf(path, sizeof(path), "%s/shelf.json", lr_data_path("cache"));
    text = lr_read_file(path, &n);
    if (!text) {
        return -1;
    }
    v = lr_json_parse(text, n);
    free(text);
    if (!v || lr_json_typeof(v) != LR_JSON_ARRAY) {
        lr_json_free(v);
        return -1;
    }
    total = lr_json_count(v);
    if (total > 5000) {
        total = 5000;
    }
    if (total == 0) {
        lr_json_free(v);
        return -1;
    }
    books = lr_xmalloc(total * sizeof(*books));
    for (i = 0; i < total; i++) {
        const lr_json *e = lr_json_at(v, i);
        lr_book *bk = &books[i];

        memset(bk, 0, sizeof(*bk));
        bk->id = (int)lr_json_obj_int(e, "id", 0);
        copy_utf8(bk->title, sizeof(bk->title),
                  lr_json_obj_string(e, "title", ""));
        copy_utf8(bk->author, sizeof(bk->author),
                  lr_json_obj_string(e, "author", ""));
        copy_utf8(bk->cover, sizeof(bk->cover),
                  lr_json_obj_string(e, "cover", ""));
        copy_utf8(bk->chapter_title, sizeof(bk->chapter_title),
                  lr_json_obj_string(e, "chapter_title", ""));
        bk->chapter_index = (int)lr_json_obj_int(e, "chapter_index", 0);
        bk->progress_percent = lr_json_obj_number(e, "progress_percent", 0);
        bk->last_read = cache_epoch_ms(e, "last_read");
        bk->mtime = lr_json_obj_int(e, "mtime", 0);
        bk->total_lines = lr_json_obj_int(e, "total_lines", 0);
        bk->in_bookshelf = (int)lr_json_obj_int(e, "in_bookshelf", 0);
        bk->bookshelf_folder_id =
            (int)lr_json_obj_int(e, "bookshelf_folder_id", 0);
    }
    lr_json_free(v);
    *out = books;
    *count = (int)total;
    return 0;
}

/* ---- progress ---------------------------------------------------------- */

int lr_cache_progress_put(int book_id, const lr_progress *p)
{
    lr_buf b;
    char path[700];
    int rc;

    if (!p) {
        return -1;
    }
    lr_buf_init(&b);
    lr_buf_addf(&b, "{\"chapter_index\":%d,\"chapter_title\":",
                p->chapter_index);
    lr_json_escape(&b, p->chapter_title);
    lr_buf_addf(&b,
                ",\"chapter_percent\":%.1f,\"progress_percent\":%.2f,"
                "\"scroll_top\":%ld,\"last_read\":%lld,"
                "\"in_bookshelf\":%d,\"pending\":%d}",
                p->chapter_percent, p->progress_percent, p->scroll_top,
                (long long)p->last_read, p->in_bookshelf,
                p->pending ? 1 : 0);
    rc = book_file(book_id, "progress.json", path, sizeof(path), 1) == 0
             ? write_atomic(path, b.p, b.len)
             : -1;
    lr_buf_free(&b);
    return rc;
}

int lr_cache_progress_get(int book_id, lr_progress *out)
{
    char path[700];
    char *text;
    size_t n = 0;
    lr_json *v;
    lr_progress p;

    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (book_file(book_id, "progress.json", path, sizeof(path), 0) != 0) {
        return -1;
    }
    text = lr_read_file(path, &n);
    if (!text) {
        return -1;
    }
    v = lr_json_parse(text, n);
    free(text);
    if (!v || lr_json_typeof(v) != LR_JSON_OBJECT) {
        lr_json_free(v);
        return -1;
    }
    memset(&p, 0, sizeof(p));
    p.chapter_index = (int)lr_json_obj_int(v, "chapter_index", 0);
    copy_utf8(p.chapter_title, sizeof(p.chapter_title),
              lr_json_obj_string(v, "chapter_title", ""));
    p.chapter_percent = lr_json_obj_number(v, "chapter_percent", 0);
    p.progress_percent = lr_json_obj_number(v, "progress_percent", 0);
    p.scroll_top = lr_json_obj_int(v, "scroll_top", 0);
    p.last_read = cache_epoch_ms(v, "last_read");
    p.in_bookshelf = (int)lr_json_obj_int(v, "in_bookshelf", 0);
    p.pending = (int)lr_json_obj_int(v, "pending", 0);
    lr_json_free(v);
    *out = p;
    return 0;
}

/* ---- bookmarks --------------------------------------------------------- */

int lr_cache_bookmarks_put(int book_id, const lr_bookmark *bms, int count)
{
    lr_buf b;
    char path[700];
    int i;
    int rc;

    if (count < 0 || count > LR_BM_MAX || (count > 0 && !bms)) {
        return -1;
    }
    lr_buf_init(&b);
    lr_buf_addc(&b, '[');
    for (i = 0; i < count; i++) {
        const lr_bookmark *bm = &bms[i];

        if (i) {
            lr_buf_addc(&b, ',');
        }
        lr_buf_addf(&b, "{\"id\":%d,\"chapter_index\":%d,\"chapter_title\":",
                    bm->id, bm->chapter_index);
        lr_json_escape(&b, bm->chapter_title);
        lr_buf_addf(&b, ",\"scroll_top\":%ld,\"text_preview\":", bm->scroll_top);
        lr_json_escape(&b, bm->text_preview);
        lr_buf_addf(&b, ",\"chapter_percent\":%.1f,\"anchor_text\":",
                    bm->chapter_percent);
        lr_json_escape(&b, bm->anchor_text);
        lr_buf_addf(&b, ",\"created_at\":%ld}", bm->created_at);
    }
    lr_buf_addc(&b, ']');
    rc = book_file(book_id, "bookmarks.json", path, sizeof(path), 1) == 0
             ? write_atomic(path, b.p, b.len)
             : -1;
    lr_buf_free(&b);
    return rc;
}

int lr_cache_bookmarks_get(int book_id, lr_bookmark **out, int *count)
{
    char path[700];
    char *text;
    size_t n = 0;
    lr_json *v;
    const lr_json *arr;
    size_t total;
    size_t i;
    lr_bookmark *bms;

    if (out) {
        *out = NULL;
    }
    if (count) {
        *count = 0;
    }
    if (!out || !count) {
        return -1;
    }
    if (book_file(book_id, "bookmarks.json", path, sizeof(path), 0) != 0) {
        return -1;
    }
    text = lr_read_file(path, &n);
    if (!text) {
        return -1;
    }
    v = lr_json_parse(text, n);
    free(text);
    if (!v) {
        return -1;
    }
    arr = v;
    if (lr_json_typeof(v) != LR_JSON_ARRAY) {
        lr_json_free(v);
        return -1;
    }
    total = lr_json_count(arr);
    if (total > LR_BM_MAX) {
        total = LR_BM_MAX;
    }
    bms = total ? lr_xmalloc(total * sizeof(*bms)) : NULL;
    for (i = 0; i < total; i++) {
        const lr_json *e = lr_json_at(arr, i);
        lr_bookmark *bm = &bms[i];

        memset(bm, 0, sizeof(*bm));
        bm->id = (int)lr_json_obj_int(e, "id", 0);
        bm->chapter_index = (int)lr_json_obj_int(e, "chapter_index", 0);
        copy_utf8(bm->chapter_title, sizeof(bm->chapter_title),
                  lr_json_obj_string(e, "chapter_title", ""));
        bm->scroll_top = lr_json_obj_int(e, "scroll_top", 0);
        copy_utf8(bm->text_preview, sizeof(bm->text_preview),
                  lr_json_obj_string(e, "text_preview", ""));
        bm->chapter_percent = lr_json_obj_number(e, "chapter_percent", 0);
        copy_utf8(bm->anchor_text, sizeof(bm->anchor_text),
                  lr_json_obj_string(e, "anchor_text", ""));
        bm->created_at = lr_json_obj_int(e, "created_at", 0);
    }
    lr_json_free(v);
    *out = bms;
    *count = (int)total;
    return 0;
}

/* ---- notes (highlights) ------------------------------------------------ */

int lr_cache_notes_put(int book_id, const lr_note *notes, int count)
{
    lr_buf b;
    char path[700];
    int i;
    int rc;

    if (count < 0 || count > LR_NOTE_MAX || (count > 0 && !notes)) {
        return -1;
    }
    lr_buf_init(&b);
    lr_buf_addc(&b, '[');
    for (i = 0; i < count; i++) {
        const lr_note *nt = &notes[i];

        if (i) {
            lr_buf_addc(&b, ',');
        }
        lr_buf_addf(&b,
                    "{\"id\":%d,\"book_id\":%d,\"chapter_index\":%d,"
                    "\"text_content\":",
                    nt->id, nt->book_id, nt->chapter_index);
        lr_json_escape(&b, nt->text_content);
        lr_buf_adds(&b, ",\"note_content\":");
        lr_json_escape(&b, nt->note_content);
        lr_buf_adds(&b, ",\"style\":");
        lr_json_escape(&b, nt->style);
        lr_buf_adds(&b, ",\"color\":");
        lr_json_escape(&b, nt->color);
        lr_buf_addf(&b, ",\"range_start\":%d,\"created_at\":%ld}",
                    nt->range_start, nt->created_at);
    }
    lr_buf_addc(&b, ']');
    rc = book_file(book_id, "notes.json", path, sizeof(path), 1) == 0
             ? write_atomic(path, b.p, b.len)
             : -1;
    lr_buf_free(&b);
    return rc;
}

int lr_cache_notes_get(int book_id, lr_note **out, int *count)
{
    char path[700];
    char *text;
    size_t n = 0;
    lr_json *v;
    const lr_json *arr;
    size_t total;
    size_t i;
    lr_note *notes;

    if (out) {
        *out = NULL;
    }
    if (count) {
        *count = 0;
    }
    if (!out || !count) {
        return -1;
    }
    if (book_file(book_id, "notes.json", path, sizeof(path), 0) != 0) {
        return -1;
    }
    text = lr_read_file(path, &n);
    if (!text) {
        return -1;
    }
    v = lr_json_parse(text, n);
    free(text);
    if (!v || lr_json_typeof(v) != LR_JSON_ARRAY) {
        lr_json_free(v);
        return -1;
    }
    arr = v;
    total = lr_json_count(arr);
    if (total > LR_NOTE_MAX) {
        total = LR_NOTE_MAX;
    }
    notes = total ? lr_xmalloc(total * sizeof(*notes)) : NULL;
    for (i = 0; i < total; i++) {
        const lr_json *e = lr_json_at(arr, i);
        lr_note *nt = &notes[i];

        memset(nt, 0, sizeof(*nt));
        nt->id = (int)lr_json_obj_int(e, "id", 0);
        nt->book_id = (int)lr_json_obj_int(e, "book_id", 0);
        nt->chapter_index = (int)lr_json_obj_int(e, "chapter_index", 0);
        copy_utf8(nt->text_content, sizeof(nt->text_content),
                  lr_json_obj_string(e, "text_content", ""));
        copy_utf8(nt->note_content, sizeof(nt->note_content),
                  lr_json_obj_string(e, "note_content", ""));
        copy_utf8(nt->style, sizeof(nt->style),
                  lr_json_obj_string(e, "style", "highlight"));
        copy_utf8(nt->color, sizeof(nt->color),
                  lr_json_obj_string(e, "color", "yellow"));
        nt->range_start = (int)lr_json_obj_int(e, "range_start", 0);
        nt->created_at = lr_json_obj_int(e, "created_at", 0);
    }
    lr_json_free(v);
    *out = notes;
    *count = (int)total;
    return 0;
}

/* ---- per-book offline cache helpers ------------------------------------- */

unsigned long lr_image_src_hash(const char *src)
{
    unsigned long h = 2166136261UL; /* FNV-1a, 32-bit */

    while (src && *src) {
        h ^= (unsigned char)*src++;
        h = (h * 16777619UL) & 0xffffffffUL;
    }
    return h;
}

void lr_image_cache_name(const char *src, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    snprintf(out, cap, "img_%08lx.bin", lr_image_src_hash(src));
}

static int cache_regular_nonempty(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

int lr_cache_chapter_exists(int book_id, int chapter)
{
    char name[32];
    char path[700];

    if (chapter < 0) {
        return 0;
    }
    snprintf(name, sizeof(name), "ch%d.html", chapter);
    if (book_file(book_id, name, path, sizeof(path), 0) != 0) {
        return 0;
    }
    return cache_regular_nonempty(path);
}

int lr_cache_blob_exists(int book_id, const char *name)
{
    char path[700];

    if (!blob_name_ok(name)) {
        return 0;
    }
    if (book_file(book_id, name, path, sizeof(path), 0) != 0) {
        return 0;
    }
    return cache_regular_nonempty(path);
}

static long long cache_dir_size(const char *path, int depth)
{
    DIR *d;
    struct dirent *de;
    long long total = 0;

    if (depth > 8) {
        return 0;
    }
    d = opendir(path);
    if (!d) {
        return 0;
    }
    while ((de = readdir(d)) != NULL) {
        char child[900];
        struct stat st;

        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (stat(child, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            total += cache_dir_size(child, depth + 1);
        } else {
            total += (long long)st.st_size;
        }
    }
    closedir(d);
    return total;
}

long long lr_cache_book_size(int book_id)
{
    char dir[700];

    if (book_id <= 0) {
        return 0;
    }
    snprintf(dir, sizeof(dir), "%s/books/%d", lr_data_path("cache"), book_id);
    return cache_dir_size(dir, 0);
}

int lr_cache_book_has_content(int book_id)
{
    char dir[700];
    DIR *d;
    struct dirent *de;
    int found = 0;

    if (book_id <= 0) {
        return 0;
    }
    snprintf(dir, sizeof(dir), "%s/books/%d", lr_data_path("cache"), book_id);
    d = opendir(dir);
    if (!d) {
        return 0;
    }
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
            strcmp(de->d_name, "progress.json") == 0 ||
            strcmp(de->d_name, "cover.img") == 0) {
            continue;
        }
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

static int cache_remove_tree(const char *path)
{
    struct stat st;

    if (lstat(path, &st) != 0) {
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *de;

        if (d) {
            while ((de = readdir(d)) != NULL) {
                char child[900];

                if (strcmp(de->d_name, ".") == 0 ||
                    strcmp(de->d_name, "..") == 0) {
                    continue;
                }
                snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
                cache_remove_tree(child);
            }
            closedir(d);
        }
        return rmdir(path) == 0 ? 0 : -1;
    }
    return remove(path) == 0 ? 0 : -1;
}

int lr_cache_book_remove_content(int book_id)
{
    char dir[700];
    DIR *d;
    struct dirent *de;
    char progress[800];

    if (book_id <= 0) {
        return -1;
    }
    snprintf(dir, sizeof(dir), "%s/books/%d", lr_data_path("cache"), book_id);
    d = opendir(dir);
    if (!d) {
        return 0;
    }
    while ((de = readdir(d)) != NULL) {
        char child[900];

        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
            strcmp(de->d_name, "progress.json") == 0) {
            continue;
        }
        snprintf(child, sizeof(child), "%s/%s", dir, de->d_name);
        cache_remove_tree(child);
    }
    closedir(d);
    snprintf(progress, sizeof(progress), "%s/progress.json", dir);
    {
        struct stat st;

        if (stat(progress, &st) != 0) {
            rmdir(dir);
        }
    }
    return 0;
}

unsigned long long lr_cache_total_size(void)
{
    long long n = cache_dir_size(lr_data_path("cache"), 0);

    return n > 0 ? (unsigned long long)n : 0ULL;
}
