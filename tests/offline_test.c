/*
 * offline_test.c — offline cache against a local fake server: current-chapter
 * onward range, chapters + declared illustrations + TOC + best-effort
 * cover/bookmarks/notes, resume semantics, PDF detection, unified status and
 * content-preserving deletion (progress.json survives).
 */

#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include "cache.h"
#include "config.h"
#include "offline.h"

/* download.c references the power tick; offline_test does not need it. */
void lr_power_activity(void)
{
}

void lr_power_idle_tick(void)
{
}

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
    char path[512];
} fake_server;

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

static void reply_bin(int fd, int status, const char *ctype, const void *body,
                      size_t len)
{
    char head[300];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d OK\r\nContent-Type: %s\r\n"
                     "Content-Length: %lu\r\nConnection: close\r\n\r\n",
                     status, ctype, (unsigned long)len);

    send_all(fd, head, (size_t)n);
    if (len) {
        send_all(fd, body, len);
    }
}

static void reply_json(int fd, const char *body)
{
    reply_bin(fd, 200, "application/json", body, strlen(body));
}

static void read_request(fake_server *s, int fd)
{
    char buf[4096];
    size_t len = 0;

    while (len < sizeof(buf) - 1) {
        ssize_t got = recv(fd, buf + len, sizeof(buf) - 1 - len, 0);

        if (got <= 0) {
            break;
        }
        len += (size_t)got;
        buf[len] = '\0';
        if (strstr(buf, "\r\n\r\n")) {
            break;
        }
    }
    s->path[0] = '\0';
    sscanf(buf, "%*s %511s", s->path);
}

static void *server_main(void *arg)
{
    fake_server *s = arg;

    while (s->served < s->requests) {
        struct pollfd pfd;
        int cfd;

        pfd.fd = s->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 8000) <= 0) {
            return NULL;
        }
        cfd = accept(s->fd, NULL, NULL);
        if (cfd < 0) {
            continue;
        }
        s->served++;
        read_request(s, cfd);
        if (strstr(s->path, "/api/books/7/toc")) {
            reply_json(cfd,
                       "{\"title\":\"Offline Book\",\"format\":\"epub\","
                       "\"toc\":[{\"title\":\"Ch1\",\"href\":\"a.html\"},"
                       "{\"title\":\"Ch2\",\"href\":\"b.html\"}]}");
        } else if (strstr(s->path, "/api/books/7/chapter/0")) {
            reply_json(cfd,
                       "{\"content\":\"<p>Hello</p><p><img "
                       "src=\\\"images/pic1.jpg\\\"></p>\"}");
        } else if (strstr(s->path, "/api/books/7/chapter/1")) {
            reply_json(cfd,
                       "{\"content\":\"<p>Second</p><p><img "
                       "src=\\\"./images/pic2.jpg\\\"></p><p><img "
                       "src=\\\"https://ext.example/x.jpg\\\"></p>\"}");
        } else if (strstr(s->path, "/api/books/7/image")) {
            static const unsigned char png[] = {0x89, 'P', 'N', 'G', 1, 2, 3,
                                                4, 5};
            reply_bin(cfd, 200, "image/png", png, sizeof(png));
        } else if (strstr(s->path, "/images/cover_7.jpg")) {
            static const unsigned char jpg[] = {0xFF, 0xD8, 0xFF, 0xD9};
            reply_bin(cfd, 200, "image/jpeg", jpg, sizeof(jpg));
        } else if (strstr(s->path, "/api/books/7/bookmarks")) {
            reply_json(cfd, "[]");
        } else if (strstr(s->path, "/api/notes/7")) {
            reply_json(cfd, "[]");
        } else if (strstr(s->path, "/api/books/8/toc")) {
            reply_json(cfd,
                       "{\"title\":\"PDF Book\",\"format\":\"pdf\","
                       "\"toc\":[]}");
        } else {
            char msg[] = "{\"error\":\"unrouted\"}";

            reply_bin(cfd, 500, "application/json", msg, strlen(msg));
        }
        close(cfd);
    }
    return NULL;
}

static int start_server(fake_server *s, pthread_t *th, int requests)
{
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int one = 1;

    memset(s, 0, sizeof(*s));
    s->requests = requests;
    s->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->fd < 0) {
        return -1;
    }
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(s->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(s->fd, 8) != 0 || getsockname(s->fd, (struct sockaddr *)&addr,
                                             &alen) != 0) {
        return -1;
    }
    s->port = (int)ntohs(addr.sin_port);
    if (pthread_create(th, NULL, server_main, s) != 0) {
        return -1;
    }
    return 0;
}

int main(void)
{
    char tmpl[] = "/tmp/lr_offline_XXXXXX";
    char *dir = mkdtemp(tmpl);
    char server[64];
    fake_server srv;
    pthread_t th;
    lr_net net;
    lr_book book;
    lr_offline_item st;
    lr_offline_item *items = NULL;
    int n;
    char err[240];
    char name[48];
    const char *crel = "images/pic1.jpg";
    const char *crel2 = "./images/pic2.jpg";
    char b64[64];

    if (!dir) {
        printf("offline_test: cannot create a temp dir\n");
        return 1;
    }
    lr_paths_init(dir, dir);
    if (start_server(&srv, &th, 9) != 0) {
        printf("offline_test: cannot start the local server\n");
        return 1;
    }
    snprintf(server, sizeof(server), "127.0.0.1:%d", srv.port);
    expect(lr_net_init(&net, server, "tok", 2, 5) == 0, "net init");

    /* Image path mapping. */
    expect(lr_image_server_path(7, "https://ext/x.jpg", b64, sizeof(b64)) ==
               0 &&
               b64[0] == '\0',
           "external image skipped");
    expect(lr_image_server_path(7, crel, b64, sizeof(b64)) == 1 &&
               strncmp(b64, "/api/books/7/image?path=", 24) == 0,
           "relative image maps to book image API");

    /* No local progress: full cache of book 7 (2 chapters + 2 images + cover +
     * bookmarks + notes; the external image in chapter 2 is skipped). */
    err[0] = '\0';
    expect(lr_offline_cache_book(&net, 7, "Offline Book", "Author",
                                 "/images/cover_7.jpg", NULL, NULL, NULL, err,
                                 sizeof(err)) == LR_OFFLINE_OK,
           "cache full book");
    if (err[0]) {
        printf("err: %s\n", err);
    }
    expect(lr_cache_chapter_exists(7, 0), "chapter 0 cached");
    expect(lr_cache_chapter_exists(7, 1), "chapter 1 cached");
    lr_image_cache_name(crel, name, sizeof(name));
    expect(lr_cache_blob_exists(7, name), "image 1 cached under reader name");
    lr_image_cache_name(crel2, name, sizeof(name));
    expect(lr_cache_blob_exists(7, name), "image 2 cached under reader name");
    expect(lr_cache_blob_exists(7, "cover.img"), "cover cached");

    memset(&book, 0, sizeof(book));
    book.id = 7;
    snprintf(book.title, sizeof(book.title), "%s", "Offline Book");
    expect(lr_offline_get(&book, 7, &st) == 0, "status of cached book");
    expect(st.state == LR_OFF_CACHE_COMPLETE, "state complete");
    expect(st.start_chapter == 0, "no progress starts at chapter 0");
    expect(st.chapters_total == 2 && st.chapters_done == 2,
           "chapter counts");
    expect(st.images_done == 2 && st.images_failed == 0, "image counts");
    expect(st.has_cache == 1 && st.bytes > 0, "cache size present");

    /* Unified list: shelf order first, then cached-only books. */
    n = lr_offline_list(&book, 1, &items);
    expect(n >= 1 && items[0].book_id == 7 &&
               items[0].state == LR_OFF_CACHE_COMPLETE,
           "offline list includes shelf book");
    lr_offline_list_free(items);

    /* PDF TOC detection returns LR_OFFLINE_IS_PDF and caches the TOC. */
    expect(lr_offline_cache_book(&net, 8, "PDF Book", "",
                                 NULL, NULL, NULL, NULL, err, sizeof(err)) ==
               LR_OFFLINE_IS_PDF,
           "PDF format detected");
    memset(&book, 0, sizeof(book));
    book.id = 8;
    expect(lr_offline_get(&book, 8, &st) == 0, "PDF book status");
    expect(st.format == LR_OFF_FMT_PDF, "PDF format reported");

    /* Deletion removes content but keeps progress.json. */
    {
        lr_progress p;

        memset(&p, 0, sizeof(p));
        p.chapter_index = 1;
        p.chapter_percent = 50.0;
        p.progress_percent = 25.0;
        p.pending = 1;
        expect(lr_cache_progress_put(7, &p) == 0, "seed progress");
    }
    expect(lr_cache_book_remove_content(7) == 0, "delete cache content");
    expect(!lr_cache_chapter_exists(7, 0) && !lr_cache_chapter_exists(7, 1),
           "chapters deleted");
    lr_image_cache_name(crel, name, sizeof(name));
    expect(!lr_cache_blob_exists(7, name), "images deleted");
    expect(!lr_cache_book_has_content(7), "no offline content left");
    {
        lr_progress p;

        expect(lr_cache_progress_get(7, &p) == 0 &&
                   p.chapter_index == 1 && p.pending == 1,
               "progress.json preserved");
    }
    expect(lr_offline_get(&book, 7, &st) == 0 &&
               st.state == LR_OFF_CACHE_NONE && !st.has_cache,
           "status becomes none after delete");

    /* Deleting a book never touches another book. */
    expect(lr_cache_chapter_exists(8, 0) == 0, "book 8 untouched");

    pthread_join(th, NULL);

    /* Current-chapter range: progress.json still says chapter 1, so the next
     * cache run starts there and never requests chapter 0 or its image. */
    {
        fake_server srv2;
        fake_server srv3;
        pthread_t th2;
        pthread_t th3;
        lr_net net2;
        lr_net net3;
        lr_progress p;

        if (start_server(&srv2, &th2, 6) != 0) {
            printf("offline_test: cannot start range server\n");
            return 1;
        }
        snprintf(server, sizeof(server), "127.0.0.1:%d", srv2.port);
        expect(lr_net_init(&net2, server, "tok", 2, 5) == 0,
               "range net init");
        err[0] = '\0';
        expect(lr_offline_cache_book(&net2, 7, "Offline Book", "Author",
                                     "/images/cover_7.jpg", NULL, NULL, NULL,
                                     err, sizeof(err)) == LR_OFFLINE_OK,
               "cache from current chapter");
        expect(!lr_cache_chapter_exists(7, 0), "earlier chapter skipped");
        expect(lr_cache_chapter_exists(7, 1), "current chapter cached");
        lr_image_cache_name(crel, name, sizeof(name));
        expect(!lr_cache_blob_exists(7, name), "earlier image skipped");
        lr_image_cache_name(crel2, name, sizeof(name));
        expect(lr_cache_blob_exists(7, name), "current image cached");
        memset(&book, 0, sizeof(book));
        book.id = 7;
        expect(lr_offline_get(&book, 7, &st) == 0, "range status");
        expect(st.state == LR_OFF_CACHE_COMPLETE && st.start_chapter == 1,
               "range complete from chapter 1");
        expect(st.chapters_total == 1 && st.chapters_done == 1 &&
                   st.images_done == 1 && st.images_failed == 0,
               "range counts relative to start");
        pthread_join(th2, NULL);

        /* Moving the reader back before the cached range makes the item
         * actionable again; caching then extends the range from chapter 0. */
        memset(&p, 0, sizeof(p));
        p.chapter_index = 0;
        expect(lr_cache_progress_put(7, &p) == 0, "move progress earlier");
        expect(lr_offline_get(&book, 7, &st) == 0 &&
                   st.state == LR_OFF_CACHE_PARTIAL &&
                   st.start_chapter == 1 && st.chapters_done == 1 &&
                   st.chapters_total == 1,
               "earlier progress exposes complete range as partial");

        if (start_server(&srv3, &th3, 4) != 0) {
            printf("offline_test: cannot start extend server\n");
            return 1;
        }
        snprintf(server, sizeof(server), "127.0.0.1:%d", srv3.port);
        expect(lr_net_init(&net3, server, "tok", 2, 5) == 0,
               "extend net init");
        err[0] = '\0';
        expect(lr_offline_cache_book(&net3, 7, "Offline Book", "Author",
                                     "/images/cover_7.jpg", NULL, NULL, NULL,
                                     err, sizeof(err)) == LR_OFFLINE_OK,
               "extend cache from earlier chapter");
        expect(lr_cache_chapter_exists(7, 0), "earlier chapter now cached");
        lr_image_cache_name(crel, name, sizeof(name));
        expect(lr_cache_blob_exists(7, name), "earlier image now cached");
        expect(lr_offline_get(&book, 7, &st) == 0 &&
                   st.state == LR_OFF_CACHE_COMPLETE &&
                   st.start_chapter == 0 && st.chapters_total == 2 &&
                   st.chapters_done == 2 && st.images_done == 2,
               "extended range complete from chapter 0");
        pthread_join(th3, NULL);
    }

    if (g_fail) {
        printf("offline_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("offline_test: ok\n");
    return 0;
}
