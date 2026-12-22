#include "api.h"

#include "json.h"

/* Copies at most cap-1 bytes and never leaves a partial UTF-8 sequence at the
 * end, so a clipped Chinese title stays valid text. */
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

/* A short, valid-UTF-8 excerpt of a response body that was not the expected
 * JSON object, so a proxy's HTML page or a bare text error is not hidden. */
static void clip_body(const lr_http *r, char *out, size_t cap)
{
    size_t i = 0;
    size_t n = 0;

    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!r->body) {
        return;
    }
    while (i < r->len && n + 1 < cap) {
        unsigned char c = (unsigned char)r->body[i];
        size_t step = 1;

        if (c < 0x80) {
            if (c == '\r' || c == '\n' || c == '\t') {
                c = ' ';
            } else if (c < 0x20 || c == 0x7F) {
                c = '?';
            }
        } else if ((c & 0xE0) == 0xC0) {
            step = 2;
        } else if ((c & 0xF0) == 0xE0) {
            step = 3;
        } else if ((c & 0xF8) == 0xF0) {
            step = 4;
        }
        if (i + step > r->len || n + step >= cap) {
            break; /* never leave half a character behind */
        }
        memcpy(out + n, r->body + i, step);
        n += step;
        i += step;
    }
    out[n] = '\0';
}

static void set_error(lr_http *r, const char *what, char *err, size_t cap)
{
    const char *msg = NULL;
    lr_json *v = NULL;

    if (!err || cap == 0) {
        return;
    }
    if (r->status == 401) {
        snprintf(err, cap, "登录已过期，请重新登录");
        return;
    }
    if (r->body && r->body[0] == '{') {
        v = lr_json_parse(r->body, r->len);
        if (v) {
            msg = lr_json_obj_string(v, "error", NULL);
            if (!msg) {
                msg = lr_json_obj_string(v, "message", NULL);
            }
        }
    }
    if (msg) {
        snprintf(err, cap, "%s (HTTP %d): %s", what, r->status, msg);
    } else if (r->status > 0) {
        char raw[120];

        clip_body(r, raw, sizeof(raw));
        if (raw[0]) {
            snprintf(err, cap, "%s (HTTP %d): %s", what, r->status, raw);
        } else {
            snprintf(err, cap, "%s (HTTP %d)", what, r->status);
        }
    } else {
        snprintf(err, cap, "%s", what);
    }
    lr_json_free(v);
}

static int ok_status(int s)
{
    return s >= 200 && s < 300;
}

int lr_api_login(lr_net *n, const char *user, const char *pass,
                 char *err, size_t cap)
{
    lr_buf body;
    lr_buf shown;
    lr_http r;
    lr_json *v;
    const char *token;
    int rc;

    lr_buf_init(&body);
    lr_buf_adds(&body, "{\"username\":");
    lr_json_escape(&body, user ? user : "");
    lr_buf_adds(&body, ",\"password\":");
    lr_json_escape(&body, pass ? pass : "");
    lr_buf_addc(&body, '}');

    /* Same body with the password masked: the log then shows exactly what was
     * sent, which is what separates a config problem from a protocol one. */
    lr_buf_init(&shown);
    lr_buf_adds(&shown, "{\"username\":");
    lr_json_escape(&shown, user ? user : "");
    lr_buf_adds(&shown, ",\"password\":\"***\"}");

    /* An empty username or password makes the server answer 400, which reads
     * like a protocol bug; the log should point at the config instead. */
    lr_log("api: login pass=%luB user=\"%s\"",
           (unsigned long)(pass ? strlen(pass) : 0), user ? user : "");
    rc = lr_http_do(n, "POST", "/api/auth/login", body.p, "application/json",
                    &r, err, cap);
    if (rc != 0) {
        lr_log("api: login transport failed: %s", err);
        lr_buf_free(&shown);
        lr_buf_free(&body);
        return -1;
    }
    if (!ok_status(r.status)) {
        if (r.status == 401) {
            /* The generic 401 text ("登录已过期") is wrong at this point: the
             * token is empty and the server means the credentials. */
            lr_json *e = r.body ? lr_json_parse(r.body, r.len) : NULL;
            const char *m = e ? lr_json_obj_string(e, "error", NULL) : NULL;

            if (!m && e) {
                m = lr_json_obj_string(e, "message", NULL);
            }
            if (m) {
                snprintf(err, cap, "用户名或密码不对：%s", m);
            } else {
                snprintf(err, cap, "用户名或密码不对 (HTTP 401)");
            }
            lr_json_free(e);
        } else {
            set_error(&r, "登录失败", err, cap);
        }
        lr_log("api: login body %luB: %s -> %s", (unsigned long)body.len,
               shown.p, err);
        lr_buf_free(&shown);
        lr_buf_free(&body);
        lr_http_free(&r);
        return -1;
    }
    lr_buf_free(&shown);
    lr_buf_free(&body);

    v = lr_json_parse(r.body, r.len);
    token = v ? lr_json_obj_string(v, "token", NULL) : NULL;
    if (!token || !token[0]) {
        char clip[160];
        const char *why = NULL;

        if (v) {
            /* Parsed, but the key is missing: the server said something else,
             * usually in "error". Quote that and never the whole object. */
            why = lr_json_obj_string(v, "error", NULL);
            if (!why) {
                why = lr_json_obj_string(v, "message", NULL);
            }
        }
        clip_body(&r, clip, sizeof(clip));
        if (why) {
            lr_log("api: login %d %luB, server says: %s", r.status,
                   (unsigned long)r.len, why);
            snprintf(err, cap, "登录失败：%s", why);
        } else {
            /* Either the body is not JSON or it is JSON our parser rejected;
             * show what it starts with. A login reply that reached this point
             * has no token, so quoting it cannot leak one. */
            lr_log("api: login %d %luB, starts with: %s", r.status,
                   (unsigned long)r.len, clip);
            snprintf(err, cap, "登录响应里没有 token (HTTP %d, %lu 字节)",
                     r.status, (unsigned long)r.len);
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    snprintf(n->token, sizeof(n->token), "%s", token);
    lr_json_free(v);
    lr_http_free(&r);
    lr_log("api: logged in");
    return 0;
}

/* last_read is epoch milliseconds (~1.8e12). JSON numbers are parsed as
 * double, so it must not pass through the 32-bit long helpers on ARM. */
static long long json_epoch_ms(const lr_json *v, const char *key)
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

static void fill_book(lr_book *b, const lr_json *v)
{
    memset(b, 0, sizeof(*b));
    b->id = (int)lr_json_obj_int(v, "id", 0);
    copy_utf8(b->title, sizeof(b->title), lr_json_obj_string(v, "title", ""));
    copy_utf8(b->author, sizeof(b->author), lr_json_obj_string(v, "author", ""));
    copy_utf8(b->chapter_title, sizeof(b->chapter_title),
              lr_json_obj_string(v, "chapter_title", ""));
    copy_utf8(b->cover, sizeof(b->cover), lr_json_obj_string(v, "cover", ""));
    b->chapter_index = (int)lr_json_obj_int(v, "chapter_index", 0);
    b->progress_percent = lr_json_obj_number(v, "progress_percent", 0);
    b->last_read = json_epoch_ms(v, "last_read");
    b->mtime = lr_json_obj_int(v, "mtime", 0);
    b->total_lines = lr_json_obj_int(v, "total_lines", 0);
    b->in_bookshelf = (int)lr_json_obj_int(v, "in_bookshelf", 0);
    b->bookshelf_folder_id = (int)lr_json_obj_int(v, "bookshelf_folder_id", 0);
    b->is_public = (int)lr_json_obj_int(v, "is_public", 0);
}

/* Fills *out and *count from a JSON array of book objects. Returns 0 on success. */
static int fill_book_list(const lr_json *arr, lr_book **out, int *count)
{
    size_t total;
    size_t i;
    lr_book *books;

    *out = NULL;
    *count = 0;
    if (!arr || lr_json_typeof(arr) != LR_JSON_ARRAY) {
        return -1;
    }
    total = lr_json_count(arr);
    if (total > 5000) {
        total = 5000;
    }
    books = total ? lr_xmalloc(total * sizeof(*books)) : NULL;
    for (i = 0; i < total; i++) {
        fill_book(&books[i], lr_json_at(arr, i));
    }
    *out = books;
    *count = (int)total;
    return 0;
}

/* One request without a parsed reply: used by the folder and batch endpoints,
 * whose replies are either empty or not needed beyond the HTTP status. */
static int api_simple(lr_net *n, const char *method, const char *path,
                      const char *body, const char *what, char *err, size_t cap)
{
    lr_http r;
    int rc;

    rc = lr_http_do(n, method, path, body, body ? "application/json" : NULL, &r,
                    err, cap);
    if (rc != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, what, err, cap);
        lr_http_free(&r);
        return -1;
    }
    lr_http_free(&r);
    return 0;
}

static void body_name(lr_buf *b, const char *name)
{
    lr_buf_adds(b, "{\"name\":");
    lr_json_escape(b, name ? name : "");
    lr_buf_addc(b, '}');
}

static void body_ids(lr_buf *b, const char *key, const int *ids, int count)
{
    int i;

    lr_buf_adds(b, "{\"");
    lr_buf_adds(b, key);
    lr_buf_adds(b, "\":[");
    for (i = 0; i < count; i++) {
        if (i) {
            lr_buf_addc(b, ',');
        }
        lr_buf_addf(b, "%d", ids[i]);
    }
    lr_buf_addc(b, ']');
}

static void body_ids_folder(lr_buf *b, const int *ids, int count,
                            int folder_id)
{
    body_ids(b, "bookIds", ids, count);
    if (folder_id > 0) {
        lr_buf_addf(b, ",\"folderId\":%d}", folder_id);
    } else {
        lr_buf_adds(b, ",\"folderId\":null}");
    }
}

static void query_param(lr_buf *b, const char *key, const char *val)
{
    lr_buf_addc(b, '&');
    lr_buf_adds(b, key);
    lr_buf_addc(b, '=');
    lr_url_encode(b, val ? val : "");
}

int lr_api_bookshelf(lr_net *n, lr_book **out, int *count,
                     char *err, size_t cap)
{
    lr_http r;
    lr_json *v;
    size_t total;
    size_t i;
    lr_book *books;

    *out = NULL;
    *count = 0;

    if (lr_http_do(n, "GET", "/api/books?in_bookshelf=1&limit=1000", NULL,
                   NULL, &r, err, cap) != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "书架读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_ARRAY) {
        snprintf(err, cap, "书架数据格式不对");
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }

    total = lr_json_count(v);
    if (total > 5000) {
        total = 5000;
    }
    books = total ? lr_xmalloc(total * sizeof(*books)) : NULL;
    for (i = 0; i < total; i++) {
        fill_book(&books[i], lr_json_at(v, i));
    }
    lr_json_free(v);
    lr_http_free(&r);

    *out = books;
    *count = (int)total;
    return 0;
}

void lr_api_books_free(lr_book *books)
{
    free(books);
}

int lr_api_shelf_folders(lr_net *n, lr_folder **out, int *count,
                         char *err, size_t cap)
{
    lr_http r;
    lr_json *v;
    size_t total;
    size_t i;
    lr_folder *folders;

    if (!out || !count) {
        return -1;
    }
    *out = NULL;
    *count = 0;

    if (lr_http_do(n, "GET", "/api/books/bookshelf/folders", NULL, NULL, &r,
                   err, cap) != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "文件夹读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_ARRAY) {
        if (err && cap > 0) {
            snprintf(err, cap, "文件夹数据格式不对");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }

    total = lr_json_count(v);
    if (total > LR_FOLDER_MAX) {
        total = LR_FOLDER_MAX;
    }
    folders = total ? lr_xmalloc(total * sizeof(*folders)) : NULL;
    for (i = 0; i < total; i++) {
        const lr_json *e = lr_json_at(v, i);

        memset(&folders[i], 0, sizeof(folders[i]));
        folders[i].id = (int)lr_json_obj_int(e, "id", 0);
        copy_utf8(folders[i].name, sizeof(folders[i].name),
                  lr_json_obj_string(e, "name", ""));
        folders[i].count = (int)lr_json_obj_int(e, "book_count", 0);
    }
    lr_json_free(v);
    lr_http_free(&r);

    *out = folders;
    *count = (int)total;
    return 0;
}

void lr_api_folders_free(lr_folder *folders)
{
    free(folders);
}

/* A PDF's table of contents is optional: the server may answer format=pdf
 * with an empty toc array, and the reader uses the PDF page count instead. */
static int toc_format_is_pdf(const char *fmt)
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

static void fill_toc(lr_toc *toc, const lr_json *v)
{
    const lr_json *arr = lr_json_get(v, "toc");
    size_t n;
    size_t i;

    memset(toc, 0, sizeof(*toc));
    copy_utf8(toc->title, sizeof(toc->title), lr_json_obj_string(v, "title", ""));
    copy_utf8(toc->format, sizeof(toc->format), lr_json_obj_string(v, "format", ""));
    toc->total_lines = lr_json_obj_int(v, "total_lines", 0);

    if (!arr || lr_json_typeof(arr) != LR_JSON_ARRAY) {
        return;
    }
    n = lr_json_count(arr);
    if (n > LR_TOC_MAX) {
        n = LR_TOC_MAX;
    }
    if (n == 0) {
        return;
    }
    toc->items = lr_xmalloc(n * sizeof(*toc->items));
    for (i = 0; i < n; i++) {
        const lr_json *e = lr_json_at(arr, i);
        lr_toc_item *it = &toc->items[i];

        memset(it, 0, sizeof(*it));
        if (lr_json_typeof(e) == LR_JSON_STRING) {
            /* Some txt books send bare titles. */
            copy_utf8(it->title, sizeof(it->title), lr_json_string(e, ""));
            continue;
        }
        copy_utf8(it->title, sizeof(it->title),
                  lr_json_obj_string(e, "title", ""));
        copy_utf8(it->href, sizeof(it->href), lr_json_obj_string(e, "href", ""));
        it->line = lr_json_obj_int(e, "line", 0);
    }
    toc->count = (int)n;
}

void lr_api_toc_free(lr_toc *toc)
{
    if (!toc) {
        return;
    }
    free(toc->items);
    toc->items = NULL;
    toc->count = 0;
}

/* The server sends `data: {...}\n\n` blocks; the last one with type=complete
 * carries the whole TocData. The App tolerates blank lines, CRs and unknown
 * event types, and so does this. */
static int parse_toc_stream(const char *body, size_t len, lr_toc *out,
                            char *err, size_t cap)
{
    lr_json *complete = NULL;
    char *stream_error = NULL;
    size_t pos = 0;
    int rc = -1;

    while (pos < len) {
        size_t end = pos;
        const char *line;
        size_t llen;
        const char *payload;
        size_t plen;
        lr_json *evt;
        const char *type;

        while (end < len && body[end] != '\n') {
            end++;
        }
        line = body + pos;
        llen = end - pos;
        pos = end < len ? end + 1 : end;

        while (llen > 0 && (line[llen - 1] == '\r' || line[llen - 1] == ' ')) {
            llen--;
        }
        if (llen < 5 || memcmp(line, "data:", 5) != 0) {
            continue;
        }
        payload = line + 5;
        plen = llen - 5;
        while (plen > 0 && (*payload == ' ' || *payload == '\t')) {
            payload++;
            plen--;
        }
        if (plen == 0) {
            continue;
        }
        evt = lr_json_parse(payload, plen);
        if (!evt) {
            continue;
        }
        type = lr_json_obj_string(evt, "type", "");
        if (strcmp(type, "complete") == 0) {
            lr_json_free(complete);
            complete = evt;
            continue;
        }
        if (strcmp(type, "error") == 0) {
            const char *msg = lr_json_obj_string(evt, "error", NULL);

            free(stream_error);
            stream_error = msg ? lr_xstrdup(msg) : NULL;
            lr_json_free(evt);
            continue;
        }
        if (lr_json_obj_int(evt, "percent", -1) >= 0) {
            lr_log("api: toc %ld%% %s",
                   lr_json_obj_int(evt, "percent", 0),
                   lr_json_obj_string(evt, "message", ""));
        }
        lr_json_free(evt);
    }

    if (stream_error) {
        snprintf(err, cap, "目录加载失败: %s", stream_error);
        free(stream_error);
        goto out;
    }
    if (complete) {
        fill_toc(out, complete);
        if (out->count == 0 && !toc_format_is_pdf(out->format)) {
            snprintf(err, cap, "目录数据为空");
            goto out;
        }
        rc = 0;
        goto out;
    }

    /* No SSE framing: the endpoint may also answer with a single JSON object. */
    {
        lr_json *v = lr_json_parse(body, len);

        if (!v || lr_json_typeof(v) != LR_JSON_OBJECT ||
            !lr_json_get(v, "toc")) {
            lr_json_free(v);
            snprintf(err, cap, "目录数据不完整");
            goto out;
        }
        fill_toc(out, v);
        lr_json_free(v);
        if (out->count == 0 && !toc_format_is_pdf(out->format)) {
            snprintf(err, cap, "目录数据为空");
            goto out;
        }
        rc = 0;
    }

out:
    lr_json_free(complete);
    return rc;
}

int lr_api_toc(lr_net *n, int book_id, lr_toc *out, char *err, size_t cap)
{
    char path[128];
    lr_http r;
    int rc;
    int saved_timeout;

    memset(out, 0, sizeof(*out));
    snprintf(path, sizeof(path), "/api/books/%d/toc?stream=true", book_id);
    /* The toc is built while the request runs and can stay silent for a long
     * time on a big book (the App allows 120 s), so the normal read timeout is
     * too tight for this one call. */
    saved_timeout = n->read_timeout;
    if (n->read_timeout < 120) {
        n->read_timeout = 120;
    }
    rc = lr_http_do(n, "GET", path, NULL, NULL, &r, err, cap);
    n->read_timeout = saved_timeout;
    if (rc != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "目录请求失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    rc = parse_toc_stream(r.body, r.len, out, err, cap);
    lr_http_free(&r);
    if (rc != 0) {
        lr_api_toc_free(out);
        return -1;
    }
    lr_log("api: toc %d entries, format=%s", out->count, out->format);
    return 0;
}

int lr_api_chapter(lr_net *n, int book_id, int chapter_index,
                   const char *href, long start, long end,
                   char **content, size_t *len, char *err, size_t cap)
{
    lr_buf path;
    lr_http r;
    lr_json *v;
    const char *text;
    char *copy;

    *content = NULL;
    if (len) {
        *len = 0;
    }

    lr_buf_init(&path);
    lr_buf_addf(&path, "/api/books/%d/chapter/%d?", book_id, chapter_index);
    if (href && href[0]) {
        lr_buf_adds(&path, "href=");
        lr_url_encode(&path, href);
    } else {
        lr_buf_addf(&path, "start=%ld&end=%ld", start, end);
    }

    if (lr_http_do(n, "GET", path.p, NULL, NULL, &r, err, cap) != 0) {
        lr_buf_free(&path);
        return -1;
    }
    lr_buf_free(&path);

    if (!ok_status(r.status)) {
        set_error(&r, "章节加载失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    text = v ? lr_json_obj_string(v, "content", NULL) : NULL;
    if (!text) {
        snprintf(err, cap, "章节内容为空");
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    copy = lr_xstrdup(text);
    if (len) {
        *len = strlen(copy);
    }
    lr_json_free(v);
    lr_http_free(&r);

    if (!copy[0]) {
        free(copy);
        snprintf(err, cap, "章节内容为空");
        return -1;
    }
    *content = copy;
    return 0;
}

int lr_api_progress_get(lr_net *n, int book_id, lr_progress *out,
                        char *err, size_t cap)
{
    char path[96];
    lr_http r;
    lr_json *v;

    memset(out, 0, sizeof(*out));
    snprintf(path, sizeof(path), "/api/books/%d/progress", book_id);
    if (lr_http_do(n, "GET", path, NULL, NULL, &r, err, cap) != 0) {
        return -1;
    }
    if (r.status == 404) {
        lr_http_free(&r);
        return 0; /* never read: start at the beginning */
    }
    if (!ok_status(r.status)) {
        set_error(&r, "进度读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v) {
        snprintf(err, cap, "进度数据格式不对");
        lr_http_free(&r);
        return -1;
    }
    out->chapter_index = (int)lr_json_obj_int(v, "chapter_index", 0);
    copy_utf8(out->chapter_title, sizeof(out->chapter_title),
              lr_json_obj_string(v, "chapter_title", ""));
    out->chapter_percent = lr_json_obj_number(v, "chapter_percent", 0);
    out->progress_percent = lr_json_obj_number(v, "progress_percent", 0);
    out->scroll_top = lr_json_obj_int(v, "scroll_top", 0);
    out->last_read = json_epoch_ms(v, "last_read");
    out->in_bookshelf = (int)lr_json_obj_int(v, "in_bookshelf", 0);
    lr_json_free(v);
    lr_http_free(&r);
    return 0;
}

int lr_api_progress_put(lr_net *n, int book_id, const lr_progress *p,
                        int force, int *retry_after_s, char *err, size_t cap)
{
    char path[96];
    lr_buf body;
    lr_http r;
    lr_json *v;
    int rc;
    int wait = 0;

    if (retry_after_s) {
        *retry_after_s = 0;
    }
    snprintf(path, sizeof(path), "/api/books/%d/progress", book_id);
    lr_buf_init(&body);
    lr_buf_addf(&body, "{\"chapter_index\":%d,\"chapter_title\":",
                p->chapter_index);
    lr_json_escape(&body, p->chapter_title);
    /* Same body as the App: chapter_percent is 0..100 (one decimal), and
     * anchor_text is sent explicitly as null so a stale anchor left by another
     * client cannot override our chapter_percent. */
    lr_buf_addf(&body,
                ",\"chapter_percent\":%.1f,\"progress_percent\":%.2f,"
                "\"anchor_text\":null,\"scroll_top\":%ld",
                p->chapter_percent, p->progress_percent, p->scroll_top);
    if (force) {
        lr_buf_adds(&body, ",\"force\":true");
    }
    lr_buf_adds(&body, "}");

    rc = lr_http_do(n, "POST", path, body.p, "application/json",
                    &r, err, cap);
    lr_buf_free(&body);
    if (rc != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "进度保存失败", err, cap);
        lr_http_free(&r);
        return -1;
    }

    /* HTTP 200 is not enough: the server says saved:false when it throttles.
     * An empty body is accepted for older servers; a non-empty body must be a
     * JSON object, otherwise a portal/proxy page must not count as synced. */
    if (r.body && r.len > 0) {
        v = lr_json_parse(r.body, r.len);
        if (!v || lr_json_typeof(v) != LR_JSON_OBJECT) {
            if (err && cap > 0) {
                snprintf(err, cap, "%s", "进度保存响应无法解析");
            }
            lr_json_free(v);
            lr_http_free(&r);
            return -1;
        }
        if (!lr_json_obj_bool(v, "saved", 1)) {
            const char *reason = lr_json_obj_string(v, "reason", "throttled");

            wait = (int)lr_json_obj_int(v, "next_save_in", 30);
            if (wait < 1) {
                wait = 30;
            }
            if (retry_after_s) {
                *retry_after_s = wait;
            }
            if (err && cap > 0) {
                snprintf(err, cap, "服务端暂存失败（%s，%d 秒后重试）", reason,
                         wait);
            }
            lr_json_free(v);
            lr_http_free(&r);
            return 1;
        }
        lr_json_free(v);
    }
    lr_http_free(&r);
    return 0;
}

static void fill_bookmark(lr_bookmark *bm, const lr_json *v)
{
    memset(bm, 0, sizeof(*bm));
    bm->id = (int)lr_json_obj_int(v, "id", 0);
    bm->chapter_index = (int)lr_json_obj_int(v, "chapter_index", 0);
    copy_utf8(bm->chapter_title, sizeof(bm->chapter_title),
              lr_json_obj_string(v, "chapter_title", ""));
    bm->scroll_top = lr_json_obj_int(v, "scroll_top", 0);
    copy_utf8(bm->text_preview, sizeof(bm->text_preview),
              lr_json_obj_string(v, "text_preview", ""));
    bm->chapter_percent = lr_json_obj_number(v, "chapter_percent", 0);
    copy_utf8(bm->anchor_text, sizeof(bm->anchor_text),
              lr_json_obj_string(v, "anchor_text", ""));
    bm->created_at = lr_json_obj_int(v, "created_at", 0);
}

int lr_api_bookmarks(lr_net *n, int book_id, lr_bookmark **out, int *count,
                     char *err, size_t cap)
{
    char path[128];
    lr_http r;
    lr_json *v;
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
    snprintf(path, sizeof(path), "/api/books/%d/bookmarks", book_id);
    if (lr_http_do(n, "GET", path, NULL, NULL, &r, err, cap) != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "书签读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_ARRAY) {
        if (err && cap > 0) {
            snprintf(err, cap, "书签数据格式不对");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    total = lr_json_count(v);
    if (total > LR_BM_MAX) {
        total = LR_BM_MAX;
    }
    bms = total ? lr_xmalloc(total * sizeof(*bms)) : NULL;
    for (i = 0; i < total; i++) {
        fill_bookmark(&bms[i], lr_json_at(v, i));
    }
    lr_json_free(v);
    lr_http_free(&r);
    *out = bms;
    *count = (int)total;
    return 0;
}

void lr_api_bookmarks_free(lr_bookmark *bms)
{
    free(bms);
}

int lr_api_bookmark_add(lr_net *n, int book_id, const lr_bookmark *bm,
                        int *new_id, char *err, size_t cap)
{
    char path[128];
    lr_buf body;
    lr_http r;
    int rc;

    if (new_id) {
        *new_id = 0;
    }
    if (!bm) {
        return -1;
    }
    snprintf(path, sizeof(path), "/api/books/%d/bookmarks", book_id);
    lr_buf_init(&body);
    lr_buf_addf(&body, "{\"chapter_index\":%d,\"chapter_title\":",
                bm->chapter_index);
    lr_json_escape(&body, bm->chapter_title);
    lr_buf_addf(&body, ",\"scroll_top\":%ld,\"text_preview\":", bm->scroll_top);
    lr_json_escape(&body, bm->text_preview);
    lr_buf_addf(&body, ",\"chapter_percent\":%.1f,\"anchor_text\":",
                bm->chapter_percent);
    lr_json_escape(&body, bm->anchor_text);
    lr_buf_addc(&body, '}');

    rc = lr_http_do(n, "POST", path, body.p, "application/json", &r, err, cap);
    lr_buf_free(&body);
    if (rc != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "书签保存失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    if (r.body && r.len > 0) {
        lr_json *v = lr_json_parse(r.body, r.len);

        if (!v || lr_json_typeof(v) != LR_JSON_OBJECT) {
            if (err && cap > 0) {
                snprintf(err, cap, "书签保存响应无法解析");
            }
            lr_json_free(v);
            lr_http_free(&r);
            return -1;
        }
        if (new_id) {
            long id = lr_json_obj_int(v, "id", 0);

            if (id > 0 && id <= 0x7FFFFFFFL) {
                *new_id = (int)id;
            }
        }
        lr_json_free(v);
    }
    lr_http_free(&r);
    return 0;
}

int lr_api_bookmark_delete(lr_net *n, int bookmark_id, char *err, size_t cap)
{
    char path[96];
    lr_http r;

    snprintf(path, sizeof(path), "/api/bookmarks/%d", bookmark_id);
    if (lr_http_do(n, "DELETE", path, NULL, NULL, &r, err, cap) != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "书签删除失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    lr_http_free(&r);
    return 0;
}

/* ---- library, folders, shelf management (P2) --------------------------- */

static lr_public_entry *parse_public_entries(const lr_json *arr, int *count)
{
    size_t total;
    size_t i;
    lr_public_entry *es;

    *count = 0;
    if (!arr || lr_json_typeof(arr) != LR_JSON_ARRAY) {
        return NULL;
    }
    total = lr_json_count(arr);
    if (total > LR_FOLDER_MAX) {
        total = LR_FOLDER_MAX;
    }
    es = total ? lr_xmalloc(total * sizeof(*es)) : NULL;
    for (i = 0; i < total; i++) {
        const lr_json *e = lr_json_at(arr, i);
        const char *name = lr_json_obj_string(e, "name", "");
        const char *path = lr_json_obj_string(e, "path", NULL);

        memset(&es[i], 0, sizeof(es[i]));
        copy_utf8(es[i].name, sizeof(es[i].name), name);
        copy_utf8(es[i].path, sizeof(es[i].path), path ? path : name);
        es[i].count = (int)lr_json_obj_int(e, "count", 0);
        es[i].mount_missing = lr_json_obj_bool(e, "mount_missing", 0);
    }
    *count = (int)total;
    return es;
}

int lr_api_repo_books(lr_net *n, int folder_id, const char *search,
                      const char *sort, int limit, int offset, lr_book **out,
                      int *count, int *total, char *err, size_t cap)
{
    lr_buf path;
    lr_http r;
    lr_json *v;
    const lr_json *arr;

    if (out) {
        *out = NULL;
    }
    if (count) {
        *count = 0;
    }
    if (total) {
        *total = 0;
    }
    if (!out || !count) {
        return -1;
    }
    lr_buf_init(&path);
    lr_buf_addf(&path, "/api/books/personal?limit=%d&offset=%d&sort=",
                limit > 0 ? limit : 100, offset > 0 ? offset : 0);
    lr_url_encode(&path, sort && sort[0] ? sort : "name_asc");
    if (search && search[0]) {
        query_param(&path, "search", search);
    }
    if (folder_id > 0) {
        lr_buf_addf(&path, "&folder_id=%d", folder_id);
    } else {
        lr_buf_adds(&path, "&root=1");
    }

    if (lr_http_do(n, "GET", path.p, NULL, NULL, &r, err, cap) != 0) {
        lr_buf_free(&path);
        return -1;
    }
    lr_buf_free(&path);
    if (!ok_status(r.status)) {
        set_error(&r, "书库读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_OBJECT) {
        if (err && cap > 0) {
            snprintf(err, cap, "书库数据格式不对");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    arr = lr_json_get(v, "books");
    if (!arr || lr_json_typeof(arr) != LR_JSON_ARRAY) {
        if (err && cap > 0) {
            snprintf(err, cap, "书库数据不完整");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    fill_book_list(arr, out, count);
    if (total) {
        long t = lr_json_obj_int(v, "total", *count);

        *total = t > 0 ? (int)t : *count;
    }
    lr_json_free(v);
    lr_http_free(&r);
    return 0;
}

int lr_api_repo_folders(lr_net *n, const char *sort, lr_repo_folder **out,
                        int *count, char *err, size_t cap)
{
    lr_buf path;
    lr_http r;
    lr_json *v;
    size_t total;
    size_t i;
    lr_repo_folder *fs;

    if (!out || !count) {
        return -1;
    }
    *out = NULL;
    *count = 0;
    lr_buf_init(&path);
    lr_buf_adds(&path, "/api/books/folders?sort=");
    lr_url_encode(&path, sort && sort[0] ? sort : "name_asc");
    if (lr_http_do(n, "GET", path.p, NULL, NULL, &r, err, cap) != 0) {
        lr_buf_free(&path);
        return -1;
    }
    lr_buf_free(&path);
    if (!ok_status(r.status)) {
        set_error(&r, "文件夹读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_ARRAY) {
        if (err && cap > 0) {
            snprintf(err, cap, "文件夹数据格式不对");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    total = lr_json_count(v);
    if (total > LR_FOLDER_MAX) {
        total = LR_FOLDER_MAX;
    }
    fs = total ? lr_xmalloc(total * sizeof(*fs)) : NULL;
    for (i = 0; i < total; i++) {
        const lr_json *e = lr_json_at(v, i);

        memset(&fs[i], 0, sizeof(fs[i]));
        fs[i].id = (int)lr_json_obj_int(e, "id", 0);
        copy_utf8(fs[i].name, sizeof(fs[i].name),
                  lr_json_obj_string(e, "name", ""));
    }
    lr_json_free(v);
    lr_http_free(&r);
    *out = fs;
    *count = (int)total;
    return 0;
}

void lr_api_repo_folders_free(lr_repo_folder *folders)
{
    free(folders);
}

int lr_api_repo_folder_create(lr_net *n, const char *name, char *err,
                              size_t cap)
{
    lr_buf body;
    int rc;

    lr_buf_init(&body);
    body_name(&body, name);
    rc = api_simple(n, "POST", "/api/books/folders", body.p, "新建文件夹失败",
                    err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_repo_folder_rename(lr_net *n, int folder_id, const char *name,
                              char *err, size_t cap)
{
    char path[96];
    lr_buf body;
    int rc;

    snprintf(path, sizeof(path), "/api/books/folders/%d/rename", folder_id);
    lr_buf_init(&body);
    body_name(&body, name);
    rc = api_simple(n, "PUT", path, body.p, "重命名失败", err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_repo_folder_delete(lr_net *n, int folder_id, char *err, size_t cap)
{
    char path[96];

    snprintf(path, sizeof(path), "/api/books/folders/%d", folder_id);
    return api_simple(n, "DELETE", path, NULL, "删除文件夹失败", err, cap);
}

int lr_api_repo_move(lr_net *n, const int *book_ids, int count, int folder_id,
                     char *err, size_t cap)
{
    lr_buf body;
    int rc;

    if (!book_ids || count <= 0) {
        return -1;
    }
    lr_buf_init(&body);
    body_ids_folder(&body, book_ids, count, folder_id);
    rc = api_simple(n, "PUT", "/api/books/move", body.p, "移动失败", err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_repo_delete(lr_net *n, const int *book_ids, int count, char *err,
                       size_t cap)
{
    lr_buf body;
    int rc;

    if (!book_ids || count <= 0) {
        return -1;
    }
    lr_buf_init(&body);
    body_ids(&body, "bookIds", book_ids, count);
    lr_buf_addc(&body, '}');
    rc = api_simple(n, "DELETE", "/api/books/batch", body.p, "删除失败", err,
                    cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_shelf_folder_create(lr_net *n, const char *name, char *err,
                               size_t cap)
{
    lr_buf body;
    int rc;

    lr_buf_init(&body);
    body_name(&body, name);
    rc = api_simple(n, "POST", "/api/books/bookshelf/folders", body.p,
                    "新建文件夹失败", err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_shelf_folder_rename(lr_net *n, int folder_id, const char *name,
                               char *err, size_t cap)
{
    char path[112];
    lr_buf body;
    int rc;

    snprintf(path, sizeof(path), "/api/books/bookshelf/folders/%d/rename",
             folder_id);
    lr_buf_init(&body);
    body_name(&body, name);
    rc = api_simple(n, "PUT", path, body.p, "重命名失败", err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_shelf_folder_delete(lr_net *n, int folder_id, char *err,
                               size_t cap)
{
    char path[112];

    snprintf(path, sizeof(path), "/api/books/bookshelf/folders/%d", folder_id);
    return api_simple(n, "DELETE", path, NULL, "删除文件夹失败", err, cap);
}

int lr_api_shelf_add(lr_net *n, const int *book_ids, int count, int folder_id,
                     char *err, size_t cap)
{
    lr_buf body;
    int rc;

    if (!book_ids || count <= 0) {
        return -1;
    }
    lr_buf_init(&body);
    body_ids_folder(&body, book_ids, count, folder_id);
    rc = api_simple(n, "PUT", "/api/books/bookshelf/batch", body.p,
                    "加入书架失败", err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_shelf_move(lr_net *n, const int *book_ids, int count, int folder_id,
                      char *err, size_t cap)
{
    lr_buf body;
    int rc;

    if (!book_ids || count <= 0) {
        return -1;
    }
    lr_buf_init(&body);
    body_ids_folder(&body, book_ids, count, folder_id);
    rc = api_simple(n, "PUT", "/api/books/bookshelf/move", body.p, "移动失败",
                    err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_shelf_remove(lr_net *n, const int *book_ids, int count, char *err,
                        size_t cap)
{
    lr_buf body;
    int rc;

    if (!book_ids || count <= 0) {
        return -1;
    }
    lr_buf_init(&body);
    body_ids(&body, "bookIds", book_ids, count);
    lr_buf_addc(&body, '}');
    rc = api_simple(n, "DELETE", "/api/books/bookshelf/batch", body.p,
                    "移出书架失败", err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_public_libraries(lr_net *n, const char *sort, lr_public_entry **out,
                            int *count, char *err, size_t cap)
{
    lr_buf path;
    lr_http r;
    lr_json *v;

    if (!out || !count) {
        return -1;
    }
    *out = NULL;
    *count = 0;
    lr_buf_init(&path);
    lr_buf_adds(&path, "/api/books/public/libraries?sort=");
    lr_url_encode(&path, sort && sort[0] ? sort : "name_asc");
    if (lr_http_do(n, "GET", path.p, NULL, NULL, &r, err, cap) != 0) {
        lr_buf_free(&path);
        return -1;
    }
    lr_buf_free(&path);
    if (!ok_status(r.status)) {
        set_error(&r, "公共书库读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_OBJECT) {
        if (err && cap > 0) {
            snprintf(err, cap, "公共书库数据格式不对");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    *out = parse_public_entries(lr_json_get(v, "folders"), count);
    lr_json_free(v);
    lr_http_free(&r);
    return 0;
}

void lr_api_public_free(lr_public_entry *entries)
{
    free(entries);
}

int lr_api_public_list(lr_net *n, const char *library, const char *path,
                       const char *search, const char *sort, int limit,
                       int offset, lr_public_entry **folders, int *nfolders,
                       lr_book **books, int *count, int *total, char *err,
                       size_t cap)
{
    lr_buf url;
    lr_http r;
    lr_json *v;
    const lr_json *arr;

    if (folders) {
        *folders = NULL;
    }
    if (nfolders) {
        *nfolders = 0;
    }
    if (books) {
        *books = NULL;
    }
    if (count) {
        *count = 0;
    }
    if (total) {
        *total = 0;
    }
    if (!books || !count) {
        return -1;
    }
    lr_buf_init(&url);
    lr_buf_adds(&url, "/api/books/public?library=");
    lr_url_encode(&url, library ? library : "");
    if (path && path[0]) {
        query_param(&url, "path", path);
    }
    lr_buf_addf(&url, "&limit=%d&offset=%d&sort=", limit > 0 ? limit : 100,
                offset > 0 ? offset : 0);
    lr_url_encode(&url, sort && sort[0] ? sort : "name_asc");
    if (search && search[0]) {
        query_param(&url, "search", search);
    }
    if (lr_http_do(n, "GET", url.p, NULL, NULL, &r, err, cap) != 0) {
        lr_buf_free(&url);
        return -1;
    }
    lr_buf_free(&url);
    if (!ok_status(r.status)) {
        set_error(&r, "公共书库读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_OBJECT) {
        if (err && cap > 0) {
            snprintf(err, cap, "公共书库数据格式不对");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    arr = lr_json_get(v, "books");
    if (arr && fill_book_list(arr, books, count) != 0) {
        *books = NULL;
        *count = 0;
    }
    if (folders && nfolders) {
        *folders = parse_public_entries(lr_json_get(v, "folders"), nfolders);
    }
    if (total) {
        long t = lr_json_obj_int(v, "total", *count);

        *total = t > 0 ? (int)t : *count;
    }
    lr_json_free(v);
    lr_http_free(&r);
    return 0;
}

/* ---- notes ------------------------------------------------------------- */

static void fill_note(lr_note *nt, const lr_json *v)
{
    memset(nt, 0, sizeof(*nt));
    nt->id = (int)lr_json_obj_int(v, "id", 0);
    nt->book_id = (int)lr_json_obj_int(v, "book_id", 0);
    nt->chapter_index = (int)lr_json_obj_int(v, "chapter_index", 0);
    copy_utf8(nt->text_content, sizeof(nt->text_content),
              lr_json_obj_string(v, "text_content", ""));
    copy_utf8(nt->note_content, sizeof(nt->note_content),
              lr_json_obj_string(v, "note_content", ""));
    copy_utf8(nt->style, sizeof(nt->style),
              lr_json_obj_string(v, "style", "highlight"));
    copy_utf8(nt->color, sizeof(nt->color),
              lr_json_obj_string(v, "color", "yellow"));
    nt->range_start = (int)lr_json_obj_int(v, "range_start", 0);
    nt->created_at = lr_json_obj_int(v, "created_at", 0);
}

int lr_api_notes(lr_net *n, int book_id, lr_note **out, int *count, char *err,
                 size_t cap)
{
    char path[64];
    lr_http r;
    lr_json *v;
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
    snprintf(path, sizeof(path), "/api/notes/%d", book_id);
    if (lr_http_do(n, "GET", path, NULL, NULL, &r, err, cap) != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "笔记读取失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    v = lr_json_parse(r.body, r.len);
    if (!v || lr_json_typeof(v) != LR_JSON_ARRAY) {
        if (err && cap > 0) {
            snprintf(err, cap, "笔记数据格式不对");
        }
        lr_json_free(v);
        lr_http_free(&r);
        return -1;
    }
    total = lr_json_count(v);
    if (total > LR_NOTE_MAX) {
        total = LR_NOTE_MAX;
    }
    notes = total ? lr_xmalloc(total * sizeof(*notes)) : NULL;
    for (i = 0; i < total; i++) {
        fill_note(&notes[i], lr_json_at(v, i));
    }
    lr_json_free(v);
    lr_http_free(&r);
    *out = notes;
    *count = (int)total;
    return 0;
}

void lr_api_notes_free(lr_note *notes)
{
    free(notes);
}

int lr_api_note_add(lr_net *n, const lr_note *note, lr_note *out, char *err,
                    size_t cap)
{
    lr_buf body;
    lr_http r;
    int rc;

    if (!note) {
        return -1;
    }
    if (out) {
        *out = *note;
    }
    lr_buf_init(&body);
    lr_buf_addf(&body, "{\"bookId\":%d,\"chapterIndex\":%d,\"textContent\":",
                note->book_id, note->chapter_index);
    lr_json_escape(&body, note->text_content);
    lr_buf_addf(&body, ",\"rangeStart\":%d,\"noteContent\":",
                note->range_start);
    lr_json_escape(&body, note->note_content);
    lr_buf_adds(&body, ",\"style\":");
    lr_json_escape(&body, note->style[0] ? note->style : "highlight");
    lr_buf_adds(&body, ",\"color\":");
    lr_json_escape(&body, note->color[0] ? note->color : "yellow");
    lr_buf_addc(&body, '}');

    rc = lr_http_do(n, "POST", "/api/notes", body.p, "application/json", &r,
                    err, cap);
    lr_buf_free(&body);
    if (rc != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        set_error(&r, "笔记保存失败", err, cap);
        lr_http_free(&r);
        return -1;
    }
    if (r.body && r.len > 0) {
        lr_json *v = lr_json_parse(r.body, r.len);

        if (!v || lr_json_typeof(v) != LR_JSON_OBJECT) {
            if (err && cap > 0) {
                snprintf(err, cap, "笔记保存响应无法解析");
            }
            lr_json_free(v);
            lr_http_free(&r);
            return -1;
        }
        if (out) {
            const char *s;
            long id = lr_json_obj_int(v, "id", 0);

            if (id > 0 && id <= 0x7FFFFFFFL) {
                out->id = (int)id;
            }
            s = lr_json_obj_string(v, "style", NULL);
            if (s) {
                copy_utf8(out->style, sizeof(out->style), s);
            }
            s = lr_json_obj_string(v, "color", NULL);
            if (s) {
                copy_utf8(out->color, sizeof(out->color), s);
            }
            s = lr_json_obj_string(v, "textContent", NULL);
            if (s) {
                copy_utf8(out->text_content, sizeof(out->text_content), s);
            }
            s = lr_json_obj_string(v, "noteContent", NULL);
            if (s) {
                copy_utf8(out->note_content, sizeof(out->note_content), s);
            }
            if (lr_json_get(v, "rangeStart")) {
                out->range_start =
                    (int)lr_json_obj_int(v, "rangeStart", out->range_start);
            }
        }
        lr_json_free(v);
    }
    lr_http_free(&r);
    return 0;
}

int lr_api_note_update(lr_net *n, int note_id, const char *style,
                       const char *note_content, char *err, size_t cap)
{
    char path[64];
    lr_buf body;
    int rc;

    if (!style && !note_content) {
        return -1;
    }
    snprintf(path, sizeof(path), "/api/notes/%d", note_id);
    lr_buf_init(&body);
    lr_buf_addc(&body, '{');
    if (style) {
        lr_buf_adds(&body, "\"style\":");
        lr_json_escape(&body, style);
        if (note_content) {
            lr_buf_addc(&body, ',');
        }
    }
    if (note_content) {
        lr_buf_adds(&body, "\"noteContent\":");
        lr_json_escape(&body, note_content);
    }
    lr_buf_addc(&body, '}');
    rc = api_simple(n, "PUT", path, body.p, "笔记保存失败", err, cap);
    lr_buf_free(&body);
    return rc;
}

int lr_api_note_delete(lr_net *n, int note_id, char *err, size_t cap)
{
    char path[64];

    snprintf(path, sizeof(path), "/api/notes/%d", note_id);
    return api_simple(n, "DELETE", path, NULL, "笔记删除失败", err, cap);
}

/* ---- images ----------------------------------------------------------- */

void lr_api_cover_path(int book_id, const char *cover, char *out, size_t cap)
{
    if (cap == 0) {
        return;
    }
    if (cover && cover[0] == '/') {
        snprintf(out, cap, "%s", cover);
    } else {
        snprintf(out, cap, "/api/books/%d/cover", book_id);
    }
}

int lr_api_fetch_binary(lr_net *n, const char *path, char **out, size_t *len,
                        char *err, size_t cap)
{
    lr_buf url;
    lr_http r;
    int rc;

    if (out) {
        *out = NULL;
    }
    if (len) {
        *len = 0;
    }
    if (!n || !path || path[0] != '/') {
        if (err && cap > 0) {
            snprintf(err, cap, "图片地址无效");
        }
        return -1;
    }

    /* The image is fetched with the same socket client as everything else,
     * so the Authorization header is already there; the query token is for
     * the static handler that ignores headers. */
    lr_buf_init(&url);
    lr_buf_adds(&url, path);
    if (n->token[0]) {
        lr_buf_addc(&url, strchr(path, '?') ? '&' : '?');
        lr_buf_adds(&url, "token=");
        lr_url_encode(&url, n->token);
    }

    rc = lr_http_do(n, "GET", url.p, NULL, NULL, &r, err, cap);
    lr_buf_free(&url);
    if (rc != 0) {
        return -1;
    }
    if (!ok_status(r.status)) {
        if (err && cap > 0) {
            snprintf(err, cap, "图片下载失败 (HTTP %d)", r.status);
        }
        lr_http_free(&r);
        return -1;
    }
    if (!r.body || r.len == 0) {
        if (err && cap > 0) {
            snprintf(err, cap, "图片内容为空");
        }
        lr_http_free(&r);
        return -1;
    }
    if (out) {
        *out = r.body;
        r.body = NULL; /* hand the buffer over, keep the length */
    }
    if (len) {
        *len = r.len;
    }
    lr_http_free(&r);
    return 0;
}
