/*
 * api_test.c — the server-facing layer against a canned local server: login,
 * shelf, the SSE toc, a chapter request with a space in the href, progress in
 * both directions, and the error paths (404, 401, plain-JSON toc).
 */

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "api.h"
#include "lr.h"
#include "net.h"

static int g_fail;

static void expect(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        g_fail++;
    }
}

typedef struct {
    int fd;
    int port;
    int requests;
    int served;
    char method[16];
    char path[512];
    char auth[128];
    char body[1024];
} fake;

static void send_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(fd, p, n, 0);

        if (w <= 0) {
            return;
        }
        p += w;
        n -= (size_t)w;
    }
}

static void reply(fake *s, int fd, int status, const char *ctype,
                  const char *body)
{
    char head[256];
    size_t len = body ? strlen(body) : 0;
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d X\r\nContent-Type: %s\r\n"
                     "Content-Length: %lu\r\nConnection: close\r\n\r\n",
                     status, ctype ? ctype : "application/json",
                     (unsigned long)len);

    send_all(fd, head, (size_t)n);
    if (len) {
        send_all(fd, body, len);
    }
    (void)s;
}

static void reply_bin(int fd, int status, const char *ctype, const void *body,
                      size_t len)
{
    char head[256];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d X\r\nContent-Type: %s\r\n"
                     "Content-Length: %lu\r\nConnection: close\r\n\r\n",
                     status, ctype ? ctype : "application/octet-stream",
                     (unsigned long)len);

    send_all(fd, head, (size_t)n);
    if (len) {
        send_all(fd, body, len);
    }
}

static void read_request(fake *s, int fd)
{
    char buf[16384];
    size_t len = 0;
    size_t head = 0;
    long clen = 0;
    const char *p;
    const char *a;
    const char *l;

    while (len < sizeof(buf) - 1) {
        ssize_t got = recv(fd, buf + len, sizeof(buf) - 1 - len, 0);

        if (got <= 0) {
            break;
        }
        len += (size_t)got;
        buf[len] = '\0';
        p = strstr(buf, "\r\n\r\n");
        if (p) {
            head = (size_t)(p - buf) + 4;
            break;
        }
    }
    s->method[0] = '\0';
    s->path[0] = '\0';
    s->auth[0] = '\0';
    s->body[0] = '\0';
    if (head == 0) {
        return;
    }
    buf[len] = '\0';
    if (sscanf(buf, "%15s %511s", s->method, s->path) != 2) {
        return;
    }
    a = strstr(buf, "Authorization: ");
    if (a && a < buf + head) {
        /* "Bearer <token>" contains a space, so %s would stop early. */
        sscanf(a + 15, "%127[^\r\n]", s->auth);
    }
    l = strstr(buf, "Content-Length: ");
    if (l && l < buf + head) {
        clen = strtol(l + 16, NULL, 10);
    }
    if (clen > 0) {
        size_t want = (size_t)clen;
        size_t have = len - head;

        if (want > sizeof(s->body) - 1) {
            want = sizeof(s->body) - 1;
        }
        memcpy(s->body, buf + head, have < want ? have : want);
        have = have < want ? have : want;
        while (have < want) {
            ssize_t got = recv(fd, s->body + have, want - have, 0);

            if (got <= 0) {
                break;
            }
            have += (size_t)got;
        }
        s->body[have] = '\0';
    }
}

static void reply_toc_chunked(int fd)
{
    static const char *const ev[] = {
        "data: {\"type\":\"progress\",\"percent\":40,\"message\":\"working\"}\n\n",
        "data: {\"type\":\"complete\",\"title\":\"\xe4\xb8\x89\xe4\xbd\x93\","
        "\"format\":\"epub\",\"total_lines\":321,\"toc\":["
        "{\"title\":\"\xe7\xac\xac\xe4\xb8\x80\xe7\xab\xa0\","
        "\"href\":\"ch1.xhtml\",\"line\":0},"
        "{\"title\":\"\xe7\xac\xac\xe4\xba\x8c\xe7\xab\xa0\","
        "\"href\":\"ch 2.xhtml\",\"line\":100}]}\n\n"
    };
    const char *head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                       "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
    int i;

    send_all(fd, head, strlen(head));
    for (i = 0; i < 2; i++) {
        char line[32];
        size_t n = strlen(ev[i]);
        int k = snprintf(line, sizeof(line), "%lx\r\n", (unsigned long)n);

        send_all(fd, line, (size_t)k);
        send_all(fd, ev[i], n);
        send_all(fd, "\r\n", 2);
    }
    send_all(fd, "0\r\n\r\n", 5);
}

static void *server_main(void *arg)
{
    fake *s = (fake *)arg;

    while (s->served < s->requests) {
        struct pollfd pfd;
        int cfd;
        int rc;
        const char *path;

        pfd.fd = s->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        rc = poll(&pfd, 1, 8000);
        if (rc <= 0) {
            return NULL;
        }
        cfd = accept(s->fd, NULL, NULL);
        if (cfd < 0) {
            continue;
        }
        s->served++;
        read_request(s, cfd);
        path = s->path;

        if (strstr(path, "/api/auth/login")) {
            if (strstr(s->body, "\"username\":\"bad\"") != NULL) {
                /* Wrong credentials: 401, but not an expired token, so the
                 * reader must show the server's own text. */
                reply(s, cfd, 401, "application/json",
                      "{\"error\":\"bad password\"}");
            } else {
                reply(s, cfd, 200, "application/json",
                      "{\"token\":\"tok-abc\",\"user\":{\"id\":1}}");
            }
        } else if (strstr(path, "/api/books?in_bookshelf=1")) {
            reply(s, cfd, 200, "application/json",
                  "[{\"id\":11,\"title\":\"\xe4\xb8\x89\xe4\xbd\x93\","
                  "\"author\":\"\xe5\x88\x98\xe6\x85\x88\xe6\xac\xa3\","
                  "\"chapter_index\":2,\"chapter_title\":\"\xe7\xac\xac\xe4\xba\x8c"
                  "\xe7\xab\xa0\",\"progress_percent\":12.5,"
                  "\"cover\":\"/images/cover_11.jpg\","
                  "\"in_bookshelf\":1,\"bookshelf_folder_id\":3,"
                  "\"mtime\":1700000000},"
                  "{\"id\":12,\"title\":\"Empty\",\"in_bookshelf\":0}]");
        } else if (strstr(path, "/api/books/bookshelf/folders")) {
            reply(s, cfd, 200, "application/json",
                  "[{\"id\":3,\"name\":\"\xe5\xb0\x8f\xe8\xaf\xb4\","
                  "\"book_count\":1},"
                  "{\"id\":4,\"name\":\"Tech\"}]");
        } else if (strstr(path, "/images/cover_11.jpg")) {
            /* Bytes that are not valid UTF-8: the body must be handed over
             * untouched, never treated as text. */
            static const unsigned char jpg[] = {0xFF, 0xD8, 0xFF, 0xD9,
                                                0x00, 0x80, 0x01};
            reply_bin(cfd, 200, "image/jpeg", jpg, sizeof(jpg));
        } else if (strstr(path, "/api/books/11/toc")) {
            reply_toc_chunked(cfd);
        } else if (strstr(path, "/api/books/12/toc")) {
            /* The fallback: no SSE, a single JSON object. */
            reply(s, cfd, 200, "application/json",
                  "{\"title\":\"Plain\",\"format\":\"txt\",\"total_lines\":9,"
                  "\"toc\":[{\"title\":\"One\",\"line\":0}]}");
        } else if (strstr(path, "/api/books/13/toc")) {
            reply(s, cfd, 401, "application/json",
                  "{\"error\":\"token invalid\"}");
        } else if (strstr(path, "/api/books/11/chapter/")) {
            reply(s, cfd, 200, "application/json",
                  "{\"content\":\"<p>\xe4\xbd\xa0\xe5\xa5\xbd</p>\"}");
        } else if (strstr(path, "/api/books/11/progress")) {
            if (strcmp(s->method, "POST") == 0) {
                if (strstr(s->body, "\"chapter_percent\":41.0") != NULL) {
                    /* What the real server says inside its 30 s window. */
                    reply(s, cfd, 200, "application/json",
                          "{\"saved\":false,\"reason\":\"throttled\","
                          "\"next_save_in\":30}");
                } else {
                    reply(s, cfd, 200, "application/json",
                          "{\"saved\":true,\"timestamp\":1700000000}");
                }
            } else {
                reply(s, cfd, 200, "application/json",
                      "{\"chapter_index\":1,\"chapter_title\":\"\xe7\xac\xac\xe4"
                      "\xba\x8c\xe7\xab\xa0\",\"chapter_percent\":37.5,"
                      "\"progress_percent\":12.25,\"scroll_top\":0,"
                      "\"in_bookshelf\":1}");
            }
        } else if (strstr(path, "/api/books/11/bookmarks")) {
            if (strcmp(s->method, "GET") == 0) {
                reply(s, cfd, 200, "application/json",
                      "[{\"id\":501,\"user_id\":1,\"book_id\":11,"
                      "\"chapter_index\":1,"
                      "\"chapter_title\":\"\xe7\xac\xac\xe4\xba\x8c\xe7\xab\xa0\","
                      "\"scroll_top\":0,"
                      "\"text_preview\":\"\xe4\xbd\xa0\xe5\xa5\xbd\xef\xbc\x8c"
                      "\xe4\xb8\x96\xe7\x95\x8c\","
                      "\"chapter_percent\":37.5,"
                      "\"anchor_text\":\"\xe4\xbd\xa0\xe5\xa5\xbd\","
                      "\"created_at\":1700000100},"
                      "{\"id\":502,\"chapter_index\":2,"
                      "\"chapter_title\":\"\xe7\xac\xac\xe4\xb8\x89\xe7\xab\xa0\","
                      "\"scroll_top\":0,\"text_preview\":\"Line two\","
                      "\"chapter_percent\":80.0,\"anchor_text\":\"\","
                      "\"created_at\":1700000200}]");
            } else {
                reply(s, cfd, 200, "application/json", "{\"id\":701}");
            }
        } else if (strstr(path, "/api/books/12/bookmarks")) {
            if (strcmp(s->method, "GET") == 0) {
                reply(s, cfd, 200, "application/json", "[]");
            } else {
                reply(s, cfd, 400, "application/json",
                      "{\"error\":\"text_preview too long\"}");
            }
        } else if (strstr(path, "/api/bookmarks/")) {
            if (strcmp(s->method, "DELETE") == 0) {
                if (strcmp(path, "/api/bookmarks/501") == 0) {
                    reply(s, cfd, 200, "application/json",
                          "{\"deleted\":true}");
                } else {
                    reply(s, cfd, 404, "application/json",
                          "{\"error\":\"not found\"}");
                }
            } else {
                reply(s, cfd, 405, "application/json",
                      "{\"error\":\"method\"}");
            }
        } else if (strstr(path, "/api/books/99/progress")) {
            reply(s, cfd, 404, "application/json", "{\"error\":\"none\"}");
        } else {
            reply(s, cfd, 500, "application/json", "{\"error\":\"unrouted\"}");
        }
        close(cfd);
    }
    return NULL;
}

static int start_server(fake *s, pthread_t *th, int requests)
{
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int one = 1;

    memset(s, 0, sizeof(*s));
    s->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->fd < 0) {
        return -1;
    }
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(s->fd, 8) != 0 ||
        getsockname(s->fd, (struct sockaddr *)&addr, &alen) != 0) {
        return -1;
    }
    s->port = (int)ntohs(addr.sin_port);
    s->requests = requests;
    if (pthread_create(th, NULL, server_main, s) != 0) {
        return -1;
    }
    return 0;
}

int main(void)
{
    fake srv;
    pthread_t th;
    char server[64];
    char err[256];
    lr_net net;
    lr_book *books = NULL;
    int count = 0;
    lr_toc toc;
    lr_progress prog;
    int wait_s = 0;
    char *content = NULL;
    size_t clen = 0;

    if (start_server(&srv, &th, 21) != 0) {
        printf("api_test: cannot start the local server\n");
        return 1;
    }
    snprintf(server, sizeof(server), "127.0.0.1:%d", srv.port);
    expect(lr_net_init(&net, server, "", 2, 5) == 0, "net init");

    err[0] = '\0';
    expect(lr_api_login(&net, "wu", "p@ss \"x\"", err, sizeof(err)) == 0,
           "login");
    expect(strcmp(net.token, "tok-abc") == 0, "token stored");
    expect(strcmp(srv.method, "POST") == 0, "login is a POST");
    expect(strstr(srv.body, "\"username\":\"wu\"") != NULL,
           "login body has the username");
    expect(strstr(srv.body, "p@ss \\\"x\\\"") != NULL,
           "login body escapes the password");

    expect(lr_api_bookshelf(&net, &books, &count, err, sizeof(err)) == 0,
           "bookshelf");
    expect(count == 2, "two books");
    if (count == 2) {
        expect(books[0].id == 11, "book id");
        expect(strcmp(books[0].title, "三体") == 0, "book title utf-8");
        expect(strcmp(books[0].author, "刘慈欣") == 0, "author utf-8");
        expect(books[0].chapter_index == 2, "chapter index");
        expect(strcmp(books[0].chapter_title, "第二章") == 0,
               "chapter title");
        expect(books[0].progress_percent == 12.5, "shelf progress");
        expect(strcmp(books[0].cover, "/images/cover_11.jpg") == 0,
               "shelf cover");
        expect(books[1].cover[0] == '\0', "missing cover is empty");
        expect(books[0].in_bookshelf == 1, "shelf flag");
        expect(books[0].bookshelf_folder_id == 3, "shelf folder id");
        expect(books[0].mtime == 1700000000L, "mtime");
        expect(books[1].id == 12 && !books[1].in_bookshelf, "second book");
    }
    expect(strcmp(srv.auth, "Bearer tok-abc") == 0,
           "bearer token on later requests");
    lr_api_books_free(books);

    err[0] = '\0';
    expect(lr_api_toc(&net, 11, &toc, err, sizeof(err)) == 0, "toc");
    expect(toc.count == 2, "toc entries");
    expect(strcmp(toc.title, "三体") == 0, "toc title");
    expect(strcmp(toc.format, "epub") == 0, "toc format");
    expect(toc.total_lines == 321, "toc total_lines");
    if (toc.count == 2) {
        expect(strcmp(toc.items[1].title, "第二章") == 0, "toc entry title");
        expect(strcmp(toc.items[1].href, "ch 2.xhtml") == 0, "toc href");
        expect(toc.items[1].line == 100, "toc line");
    }
    lr_api_toc_free(&toc);

    expect(lr_api_chapter(&net, 11, 1, "ch 2.xhtml", 0, 0, &content, &clen,
                          err, sizeof(err)) == 0,
           "chapter");
    expect(content && strcmp(content, "<p>你好</p>") == 0, "chapter content");
    expect(clen == strlen("<p>你好</p>"), "chapter length");
    expect(strstr(srv.path, "href=ch%202.xhtml") != NULL,
           "href is percent-encoded");
    free(content);

    expect(lr_api_chapter(&net, 11, 0, "", 10, 20, &content, &clen, err,
                          sizeof(err)) == 0,
           "chapter by line range");
    expect(strstr(srv.path, "start=10&end=20") != NULL, "start/end query");
    free(content);

    err[0] = '\0';
    expect(lr_api_progress_get(&net, 11, &prog, err, sizeof(err)) == 0,
           "progress get");
    expect(prog.chapter_index == 1, "progress chapter");
    expect(strcmp(prog.chapter_title, "第二章") == 0, "progress title");
    expect(prog.chapter_percent == 37.5, "chapter percent");
    expect(prog.progress_percent == 12.25, "global percent");

    prog.chapter_percent = 40;
    prog.progress_percent = 13.75;
    expect(lr_api_progress_put(&net, 11, &prog, 0, NULL, err, sizeof(err)) == 0,
           "progress put");
    expect(strcmp(srv.method, "POST") == 0, "progress put is a POST");
    expect(strstr(srv.body, "\"chapter_index\":1") != NULL, "put chapter");
    expect(strstr(srv.body, "\"chapter_percent\":40.0") != NULL,
           "put chapter percent in 0..100");
    expect(strstr(srv.body, "\"anchor_text\":null") != NULL,
           "put clears the anchor");
    expect(strstr(srv.body, "\"force\"") == NULL, "normal put is not forced");
    expect(strstr(srv.body, "\"scroll_top\":0") != NULL, "put scroll_top");

    /* HTTP 200 with saved:false is a throttled write, not a success. */
    prog.chapter_percent = 41.0;
    wait_s = 0;
    expect(lr_api_progress_put(&net, 11, &prog, 0, &wait_s, err,
                               sizeof(err)) == 1,
           "throttled reply is not saved");
    expect(wait_s == 30, "throttled retry delay");

    prog.chapter_percent = 42.5;
    expect(lr_api_progress_put(&net, 11, &prog, 1, NULL, err, sizeof(err)) ==
               0,
           "forced progress put");
    expect(strstr(srv.body, "\"chapter_percent\":42.5") != NULL,
           "one decimal percent");
    expect(strstr(srv.body, "\"force\":true") != NULL, "force flag");

    err[0] = '\0';
    expect(lr_api_progress_get(&net, 99, &prog, err, sizeof(err)) == 0,
           "404 progress is not an error");
    expect(prog.chapter_index == 0 && prog.progress_percent == 0,
           "404 progress is zeroed");

    err[0] = '\0';
    expect(lr_api_toc(&net, 12, &toc, err, sizeof(err)) == 0,
           "plain-json toc");
    expect(toc.count == 1 && strcmp(toc.items[0].title, "One") == 0,
           "plain-json toc entry");
    lr_api_toc_free(&toc);

    err[0] = '\0';
    expect(lr_api_toc(&net, 13, &toc, err, sizeof(err)) != 0, "401 fails");
    expect(strstr(err, "登录") != NULL, "401 message mentions login");

    /* ---- bookmarks: list, empty list, add, error paths, delete ------- */
    {
        lr_bookmark *bms = NULL;
        lr_bookmark bm;
        int nb = -1;
        int new_id = 0;

        err[0] = '\0';
        expect(lr_api_bookmarks(&net, 11, &bms, &nb, err, sizeof(err)) == 0,
               "bookmarks get");
        expect(nb == 2 && bms != NULL, "two bookmarks");
        if (nb == 2 && bms) {
            expect(bms[0].id == 501, "bookmark id");
            expect(bms[0].chapter_index == 1, "bookmark chapter");
            expect(strcmp(bms[0].chapter_title, "第二章") == 0,
                   "bookmark chapter title");
            expect(bms[0].scroll_top == 0, "bookmark scroll_top");
            expect(strcmp(bms[0].text_preview, "你好，世界") == 0,
                   "bookmark preview utf8");
            expect(bms[0].chapter_percent > 37.49 &&
                       bms[0].chapter_percent < 37.51,
                   "bookmark chapter percent");
            expect(strcmp(bms[0].anchor_text, "你好") == 0,
                   "bookmark anchor");
            expect(bms[0].created_at == 1700000100L, "bookmark created_at");
            expect(bms[1].id == 502 && bms[1].anchor_text[0] == '\0',
                   "second bookmark");
            expect(bms[1].chapter_percent > 79.99 &&
                       bms[1].chapter_percent < 80.01,
                   "second bookmark percent");
        }
        lr_api_bookmarks_free(bms);

        bms = (lr_bookmark *)1;
        nb = 99;
        err[0] = '\0';
        expect(lr_api_bookmarks(&net, 12, &bms, &nb, err, sizeof(err)) == 0,
               "empty bookmark list is success");
        expect(bms == NULL && nb == 0, "empty list clears outputs");

        memset(&bm, 0, sizeof(bm));
        bm.chapter_index = 1;
        snprintf(bm.chapter_title, sizeof(bm.chapter_title), "%s", "第二章");
        bm.scroll_top = 0;
        snprintf(bm.text_preview, sizeof(bm.text_preview), "%s",
                 "你好 \"quoted\"\\");
        bm.chapter_percent = 42.5;
        snprintf(bm.anchor_text, sizeof(bm.anchor_text), "%s", "你好");
        err[0] = '\0';
        expect(lr_api_bookmark_add(&net, 11, &bm, &new_id, err,
                                   sizeof(err)) == 0,
               "bookmark add");
        expect(new_id == 701, "bookmark add returns new id");
        expect(strcmp(srv.method, "POST") == 0, "bookmark add is POST");
        expect(strcmp(srv.path, "/api/books/11/bookmarks") == 0,
               "bookmark add path");
        expect(strstr(srv.body, "\"chapter_index\":1") != NULL,
               "bookmark body chapter");
        expect(strstr(srv.body, "\"chapter_title\":\"第二章\"") != NULL,
               "bookmark body title");
        expect(strstr(srv.body, "\"scroll_top\":0") != NULL,
               "bookmark body scroll_top");
        expect(strstr(srv.body, "\\\"quoted\\\"") != NULL,
               "bookmark body escapes quotes");
        expect(strstr(srv.body, "\"chapter_percent\":42.5") != NULL,
               "bookmark body percent one decimal");
        expect(strstr(srv.body, "\"anchor_text\":\"你好\"") != NULL,
               "bookmark body anchor");

        new_id = 123;
        err[0] = '\0';
        expect(lr_api_bookmark_add(&net, 12, &bm, &new_id, err,
                                   sizeof(err)) != 0,
               "bookmark add error");
        expect(new_id == 0, "failed add clears id");
        expect(strstr(err, "text_preview too long") != NULL,
               "add error shows server message");

        err[0] = '\0';
        expect(lr_api_bookmark_delete(&net, 501, err, sizeof(err)) == 0,
               "bookmark delete");
        expect(strcmp(srv.method, "DELETE") == 0, "delete uses DELETE");
        expect(strcmp(srv.path, "/api/bookmarks/501") == 0, "delete path");

        err[0] = '\0';
        expect(lr_api_bookmark_delete(&net, 999, err, sizeof(err)) != 0,
               "delete missing fails");
        expect(strstr(err, "not found") != NULL,
               "delete error shows server message");
    }

    /* ---- folders, covers: the shelf's extra data --------------------- */
    {
        lr_folder *folders = NULL;
        int nf = -1;
        char *data = NULL;
        size_t dlen = 0;

        err[0] = '\0';
        expect(lr_api_shelf_folders(&net, &folders, &nf, err, sizeof(err)) ==
                   0,
               "shelf folders");
        expect(nf == 2 && folders != NULL, "two folders");
        if (nf == 2 && folders) {
            expect(folders[0].id == 3, "folder id");
            expect(strcmp(folders[0].name, "小说") == 0, "folder name utf8");
            expect(folders[0].count == 1, "folder book_count");
            expect(folders[1].id == 4 && folders[1].count == 0,
                   "missing book_count is 0");
        }
        lr_api_folders_free(folders);

        err[0] = '\0';
        expect(lr_api_fetch_binary(&net, "/images/cover_11.jpg", &data, &dlen,
                                   err, sizeof(err)) == 0,
               "cover download");
        expect(dlen == 7 && data != NULL, "cover length");
        if (dlen == 7 && data) {
            const unsigned char *p = (const unsigned char *)data;

            expect(p[0] == 0xFF && p[3] == 0xD9 && p[5] == 0x80,
                   "cover bytes are untouched");
        }
        expect(strstr(srv.path, "token=tok-abc") != NULL,
               "cover request carries the token in the query");
        free(data);

        err[0] = '\0';
        expect(lr_api_fetch_binary(&net, "relative.jpg", &data, &dlen, err,
                                   sizeof(err)) != 0,
               "non-absolute image path rejected");
        expect(data == NULL && dlen == 0, "failed fetch clears outputs");

        lr_api_cover_path(9, "/images/cover_9.jpg", err, sizeof(err));
        expect(strcmp(err, "/images/cover_9.jpg") == 0, "cover path kept");
        lr_api_cover_path(9, "", err, sizeof(err));
        expect(strcmp(err, "/api/books/9/cover") == 0, "cover fallback path");
    }

    err[0] = '\0';
    expect(lr_api_login(&net, "bad", "x", err, sizeof(err)) != 0,
           "wrong password fails");
    expect(strstr(err, "bad password") != NULL,
           "wrong password shows the server message");

    pthread_join(th, NULL);

    if (g_fail) {
        printf("api_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("api_test: ok\n");
    return 0;
}
