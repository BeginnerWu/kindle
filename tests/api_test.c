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
                  "\"last_read\":1797929950537,"
                  "\"mtime\":1700000000},"
                  "{\"id\":12,\"title\":\"Empty\",\"in_bookshelf\":0}]");
        } else if (strstr(path, "/api/books/bookshelf/folders")) {
            if (strcmp(s->method, "GET") == 0) {
                reply(s, cfd, 200, "application/json",
                      "[{\"id\":3,\"name\":\"\xe5\xb0\x8f\xe8\xaf\xb4\","
                      "\"book_count\":1},"
                      "{\"id\":4,\"name\":\"Tech\"}]");
            } else {
                reply(s, cfd, 200, "application/json", "{}");
            }
        } else if (strstr(path, "/api/books/bookshelf/batch") ||
                   strstr(path, "/api/books/bookshelf/move")) {
            reply(s, cfd, 200, "application/json", "{}");
        } else if (strstr(path, "/api/books/personal?")) {
            if (strstr(path, "search=bad")) {
                reply(s, cfd, 500, "application/json",
                      "{\"error\":\"boom\"}");
            } else if (strstr(path, "folder_id=21")) {
                reply(s, cfd, 200, "application/json",
                      "{\"books\":[{\"id\":31,\"title\":\"Folder Book\","
                      "\"author\":\"A\",\"in_bookshelf\":0}],\"total\":5}");
            } else {
                reply(s, cfd, 200, "application/json",
                      "{\"books\":[{\"id\":11,\"title\":\"\xe4\xb8\x89\xe4\xbd\x93\","
                      "\"author\":\"\xe5\x88\x98\xe6\x85\x88\xe6\xac\xa3\","
                      "\"cover\":\"/images/cover_11.jpg\",\"in_bookshelf\":1},"
                      "{\"id\":12,\"title\":\"Empty\"}],\"total\":2}");
            }
        } else if (strcmp(path, "/api/books/folders") == 0) {
            reply(s, cfd, 200, "application/json", "{\"id\":23}");
        } else if (strstr(path, "/api/books/folders?") ||
                   strstr(path, "/api/books/folders/")) {
            if (strcmp(s->method, "GET") == 0) {
                reply(s, cfd, 200, "application/json",
                      "[{\"id\":21,\"name\":\"\xe5\xb0\x8f\xe8\xaf\xb4\"},"
                      "{\"id\":22,\"name\":\"Tech\"}]");
            } else if (strcmp(s->method, "DELETE") == 0 &&
                       strcmp(path, "/api/books/folders/999") == 0) {
                reply(s, cfd, 404, "application/json",
                      "{\"error\":\"folder not found\"}");
            } else {
                reply(s, cfd, 200, "application/json", "{}");
            }
        } else if (strcmp(path, "/api/books/move") == 0) {
            reply(s, cfd, 200, "application/json", "{}");
        } else if (strcmp(path, "/api/books/batch") == 0) {
            reply(s, cfd, 200, "application/json", "{}");
        } else if (strstr(path, "/api/books/public/libraries")) {
            reply(s, cfd, 200, "application/json",
                  "{\"folders\":[{\"id\":8,\"name\":\"\xe5\x9b\xbe\xe4\xb9\xa6"
                  "\xe9\xa6\x86\",\"count\":76,\"isLibrary\":true,"
                  "\"mount_missing\":false}],\"books\":[],\"total\":0}");
        } else if (strstr(path, "/api/books/public?")) {
            if (strstr(path, "library=missing")) {
                reply(s, cfd, 500, "application/json",
                      "{\"error\":\"bad lib\"}");
            } else {
                reply(s, cfd, 200, "application/json",
                      "{\"folders\":[{\"name\":\"\xe5\xad\x90\xe7\x9b\xae"
                      "\xe5\xbd\x95\",\"path\":\"sub/dir\",\"count\":3,"
                      "\"mount_missing\":true}],"
                      "\"books\":[{\"id\":41,\"title\":\"Public Book\","
                      "\"is_public\":1,\"in_bookshelf\":0},{\"id\":42,"
                      "\"title\":\"Second\"}],\"total\":9}");
            }
        } else if (strstr(path, "/api/notes/")) {
            if (strcmp(s->method, "GET") == 0) {
                if (strcmp(path, "/api/notes/11") == 0) {
                    reply(s, cfd, 200, "application/json",
                          "[{\"id\":901,\"book_id\":11,\"chapter_index\":2,"
                          "\"text_content\":\"\xe4\xbd\xa0\xe5\xa5\xbd\xe4\xb8"
                          "\x96\xe7\x95\x8c\","
                          "\"note_content\":\"\xe6\x84\x9f\xe6\x83\xb3\","
                          "\"style\":\"underline\",\"color\":\"blue\","
                          "\"range_start\":1,\"created_at\":1700000300},"
                          "{\"id\":902,\"book_id\":11,\"chapter_index\":0,"
                          "\"text_content\":\"plain\",\"note_content\":\"\","
                          "\"range_start\":0,\"created_at\":1700000400}]");
                } else if (strcmp(path, "/api/notes/12") == 0) {
                    reply(s, cfd, 200, "application/json", "[]");
                } else if (strcmp(path, "/api/notes/13") == 0) {
                    reply(s, cfd, 401, "application/json",
                          "{\"error\":\"token expired\"}");
                } else {
                    reply(s, cfd, 200, "application/json", "{}");
                }
            } else if (strcmp(s->method, "PUT") == 0) {
                if (strcmp(path, "/api/notes/777") == 0) {
                    reply(s, cfd, 400, "application/json",
                          "{\"error\":\"style invalid\"}");
                } else {
                    reply(s, cfd, 200, "application/json", "{\"ok\":true}");
                }
            } else {
                if (strcmp(path, "/api/notes/999") == 0) {
                    reply(s, cfd, 404, "application/json",
                          "{\"error\":\"note not found\"}");
                } else {
                    reply(s, cfd, 200, "application/json",
                          "{\"deleted\":true}");
                }
            }
        } else if (strcmp(path, "/api/notes") == 0) {
            if (strstr(s->body, "\"bookId\":12") != NULL) {
                reply(s, cfd, 400, "application/json",
                      "{\"error\":\"text too long\"}");
            } else {
                reply(s, cfd, 200, "application/json",
                      "{\"id\":901,\"bookId\":11,\"chapterIndex\":2,"
                      "\"textContent\":\"\xe4\xbd\xa0\xe5\xa5\xbd\","
                      "\"rangeStart\":4,\"noteContent\":\"server note\","
                      "\"style\":\"underline\",\"color\":\"blue\"}");
            }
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
                      "\"last_read\":1797863704778,"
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

    if (start_server(&srv, &th, 54) != 0) {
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
        expect(books[0].last_read == 1797929950537LL,
               "last_read is 64-bit epoch ms");
        expect(books[1].last_read == 0, "missing last_read is zero");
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
    expect(prog.last_read == 1797863704778LL,
           "progress last_read is 64-bit epoch ms");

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
    expect(prog.chapter_index == 0 && prog.progress_percent == 0 &&
               prog.last_read == 0,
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

    /* ---- P2: personal library, folders, batch and public library ------- */
    {
        lr_book *rbooks = NULL;
        int rc_count = -1;
        int rtotal = -1;
        lr_repo_folder *rf = NULL;
        int nrf = -1;
        const int ids2[2] = {11, 12};
        const int ids1[1] = {11};
        lr_public_entry *pe = NULL;
        int npe = -1;
        int pnf = -1;
        lr_book *pbooks = NULL;
        int pcount = -1;
        int ptotal = -1;

        err[0] = '\0';
        expect(lr_api_repo_books(&net, 0, "三体", "name_desc", 50, 0, &rbooks,
                                 &rc_count, &rtotal, err, sizeof(err)) == 0,
               "repo root books");
        expect(strcmp(srv.method, "GET") == 0, "repo books is GET");
        expect(strstr(srv.path, "/api/books/personal?") != NULL,
               "repo books path");
        expect(strstr(srv.path, "limit=50&offset=0&sort=name_desc") != NULL,
               "repo books limit and sort");
        expect(strstr(srv.path, "search=%E4%B8%89%E4%BD%93") != NULL,
               "repo books search encoded");
        expect(strstr(srv.path, "&root=1") != NULL, "repo root flag");
        expect(strstr(srv.path, "folder_id=") == NULL,
               "repo root has no folder_id");
        expect(rc_count == 2 && rtotal == 2 && rbooks != NULL,
               "repo books parsed");
        if (rc_count == 2 && rbooks) {
            expect(rbooks[0].id == 11 &&
                       strcmp(rbooks[0].title, "三体") == 0,
                   "repo book title");
            expect(strcmp(rbooks[0].author, "刘慈欣") == 0,
                   "repo book author");
            expect(strcmp(rbooks[0].cover, "/images/cover_11.jpg") == 0,
                   "repo book cover");
            expect(rbooks[0].in_bookshelf == 1, "repo book shelf flag");
            expect(rbooks[1].id == 12 && rbooks[1].in_bookshelf == 0,
                   "repo second book");
        }
        lr_api_books_free(rbooks);
        rbooks = NULL;

        expect(lr_api_repo_books(&net, 21, NULL, NULL, 0, 100, &rbooks,
                                 &rc_count, &rtotal, err, sizeof(err)) == 0,
               "repo folder books");
        expect(strstr(srv.path, "limit=100&offset=100&sort=name_asc") != NULL,
               "repo books defaults");
        expect(strstr(srv.path, "&folder_id=21") != NULL,
               "repo folder id");
        expect(strstr(srv.path, "root=1") == NULL &&
                   strstr(srv.path, "search=") == NULL,
               "repo folder omits root and search");
        expect(rc_count == 1 && rtotal == 5, "repo total from server");
        if (rc_count == 1 && rbooks) {
            expect(rbooks[0].id == 31 &&
                       strcmp(rbooks[0].title, "Folder Book") == 0,
                   "repo folder book");
        }
        lr_api_books_free(rbooks);
        rbooks = NULL;

        err[0] = '\0';
        expect(lr_api_repo_books(&net, 0, "bad", NULL, 10, 0, &rbooks,
                                 &rc_count, &rtotal, err, sizeof(err)) != 0,
               "repo books server error");
        expect(rbooks == NULL && rc_count == 0 && rtotal == 0,
               "failed repo books clears outputs");
        expect(strstr(err, "boom") != NULL, "repo error shows server text");

        err[0] = '\0';
        expect(lr_api_repo_folders(&net, "name_desc", &rf, &nrf, err,
                                   sizeof(err)) == 0,
               "repo folders");
        expect(strcmp(srv.path, "/api/books/folders?sort=name_desc") == 0,
               "repo folders path");
        expect(nrf == 2 && rf != NULL, "two repo folders");
        if (nrf == 2 && rf) {
            expect(rf[0].id == 21 && strcmp(rf[0].name, "小说") == 0,
                   "repo folder 1");
            expect(rf[1].id == 22 && strcmp(rf[1].name, "Tech") == 0,
                   "repo folder 2");
        }
        lr_api_repo_folders_free(rf);

        err[0] = '\0';
        expect(lr_api_repo_folders(&net, NULL, &rf, &nrf, err, sizeof(err)) ==
                   0,
               "repo folders default sort");
        expect(strcmp(srv.path, "/api/books/folders?sort=name_asc") == 0,
               "repo folders default sort path");
        lr_api_repo_folders_free(rf);

        err[0] = '\0';
        expect(lr_api_repo_folder_create(&net, "新\"文件夹", err,
                                         sizeof(err)) == 0,
               "repo folder create");
        expect(strcmp(srv.method, "POST") == 0 &&
                   strcmp(srv.path, "/api/books/folders") == 0,
               "repo folder create request");
        expect(strcmp(srv.body, "{\"name\":\"新\\\"文件夹\"}") == 0,
               "repo folder create body");

        err[0] = '\0';
        expect(lr_api_repo_folder_rename(&net, 21, "改名", err, sizeof(err)) ==
                   0,
               "repo folder rename");
        expect(strcmp(srv.method, "PUT") == 0 &&
                   strcmp(srv.path, "/api/books/folders/21/rename") == 0,
               "repo folder rename request");
        expect(strcmp(srv.body, "{\"name\":\"改名\"}") == 0,
               "repo folder rename body");

        err[0] = '\0';
        expect(lr_api_repo_folder_delete(&net, 21, err, sizeof(err)) == 0,
               "repo folder delete");
        expect(strcmp(srv.method, "DELETE") == 0 &&
                   strcmp(srv.path, "/api/books/folders/21") == 0,
               "repo folder delete request");
        err[0] = '\0';
        expect(lr_api_repo_folder_delete(&net, 999, err, sizeof(err)) != 0,
               "repo folder delete missing fails");
        expect(strstr(err, "folder not found") != NULL,
               "repo folder delete error text");

        err[0] = '\0';
        expect(lr_api_repo_move(&net, ids2, 2, 21, err, sizeof(err)) == 0,
               "repo move");
        expect(strcmp(srv.method, "PUT") == 0 &&
                   strcmp(srv.path, "/api/books/move") == 0,
               "repo move request");
        expect(strcmp(srv.body, "{\"bookIds\":[11,12],\"folderId\":21}") == 0,
               "repo move body");
        err[0] = '\0';
        expect(lr_api_repo_move(&net, ids1, 1, 0, err, sizeof(err)) == 0,
               "repo move to root");
        expect(strcmp(srv.body, "{\"bookIds\":[11],\"folderId\":null}") == 0,
               "repo move root body");
        expect(lr_api_repo_move(&net, ids1, 0, 0, err, sizeof(err)) != 0,
               "repo move empty rejected");

        err[0] = '\0';
        expect(lr_api_repo_delete(&net, ids2, 2, err, sizeof(err)) == 0,
               "repo delete");
        expect(strcmp(srv.method, "DELETE") == 0 &&
                   strcmp(srv.path, "/api/books/batch") == 0,
               "repo delete request");
        expect(strcmp(srv.body, "{\"bookIds\":[11,12]}") == 0,
               "repo delete body");

        /* Bookshelf folders and batch operations. */
        err[0] = '\0';
        expect(lr_api_shelf_folder_create(&net, "书架夹", err, sizeof(err)) ==
                   0,
               "shelf folder create");
        expect(strcmp(srv.method, "POST") == 0 &&
                   strcmp(srv.path, "/api/books/bookshelf/folders") == 0,
               "shelf folder create request");
        expect(strcmp(srv.body, "{\"name\":\"书架夹\"}") == 0,
               "shelf folder create body");
        err[0] = '\0';
        expect(lr_api_shelf_folder_rename(&net, 3, "换个名", err,
                                          sizeof(err)) == 0,
               "shelf folder rename");
        expect(strcmp(srv.method, "PUT") == 0 &&
                   strcmp(srv.path, "/api/books/bookshelf/folders/3/rename") ==
                       0,
               "shelf folder rename request");
        err[0] = '\0';
        expect(lr_api_shelf_folder_delete(&net, 3, err, sizeof(err)) == 0,
               "shelf folder delete");
        expect(strcmp(srv.method, "DELETE") == 0 &&
                   strcmp(srv.path, "/api/books/bookshelf/folders/3") == 0,
               "shelf folder delete request");

        err[0] = '\0';
        expect(lr_api_shelf_add(&net, ids1, 1, 3, err, sizeof(err)) == 0,
               "shelf add to folder");
        expect(strcmp(srv.method, "PUT") == 0 &&
                   strcmp(srv.path, "/api/books/bookshelf/batch") == 0,
               "shelf add request");
        expect(strcmp(srv.body, "{\"bookIds\":[11],\"folderId\":3}") == 0,
               "shelf add body");
        err[0] = '\0';
        expect(lr_api_shelf_add(&net, ids2, 2, 0, err, sizeof(err)) == 0,
               "shelf add to root");
        expect(strcmp(srv.body, "{\"bookIds\":[11,12],\"folderId\":null}") ==
                   0,
               "shelf add root body");
        err[0] = '\0';
        expect(lr_api_shelf_move(&net, ids1, 1, 0, err, sizeof(err)) == 0,
               "shelf move");
        expect(strcmp(srv.method, "PUT") == 0 &&
                   strcmp(srv.path, "/api/books/bookshelf/move") == 0,
               "shelf move request");
        expect(strcmp(srv.body, "{\"bookIds\":[11],\"folderId\":null}") == 0,
               "shelf move body");
        err[0] = '\0';
        expect(lr_api_shelf_remove(&net, ids2, 2, err, sizeof(err)) == 0,
               "shelf remove");
        expect(strcmp(srv.method, "DELETE") == 0 &&
                   strcmp(srv.path, "/api/books/bookshelf/batch") == 0,
               "shelf remove request");
        expect(strcmp(srv.body, "{\"bookIds\":[11,12]}") == 0,
               "shelf remove body");
        expect(lr_api_shelf_remove(&net, ids2, 0, err, sizeof(err)) != 0,
               "shelf remove empty rejected");

        /* Public library. */
        err[0] = '\0';
        expect(lr_api_public_libraries(&net, "time_desc", &pe, &npe, err,
                                       sizeof(err)) == 0,
               "public libraries");
        expect(strcmp(srv.path, "/api/books/public/libraries?sort=time_desc") ==
                   0,
               "public libraries path");
        expect(npe == 1 && pe != NULL, "one public library entry");
        if (npe == 1 && pe) {
            expect(strcmp(pe[0].name, "图书馆") == 0,
                   "public library name utf8");
            expect(strcmp(pe[0].path, "图书馆") == 0,
                   "public library path falls back to name");
            expect(pe[0].count == 76, "public library count");
            expect(pe[0].mount_missing == 0, "public library not missing");
        }
        lr_api_public_free(pe);
        pe = NULL;

        err[0] = '\0';
        expect(lr_api_public_list(&net, "lib1", "sub/dir", "三体", "time_desc",
                                  20, 40, &pe, &pnf, &pbooks, &pcount,
                                  &ptotal, err, sizeof(err)) == 0,
               "public list");
        expect(strstr(srv.path, "/api/books/public?library=lib1") != NULL,
               "public list path");
        expect(strstr(srv.path, "path=sub%2Fdir") != NULL,
               "public list path encoded");
        expect(strstr(srv.path, "limit=20&offset=40&sort=time_desc") != NULL,
               "public list paging");
        expect(strstr(srv.path, "search=%E4%B8%89%E4%BD%93") != NULL,
               "public list search encoded");
        expect(pnf == 1 && pe != NULL, "public list folders");
        if (pnf == 1 && pe) {
            expect(strcmp(pe[0].name, "子目录") == 0, "public subfolder name");
            expect(strcmp(pe[0].path, "sub/dir") == 0,
                   "public subfolder path");
            expect(pe[0].count == 3, "public subfolder count");
            expect(pe[0].mount_missing == 1, "public subfolder missing flag");
        }
        expect(pcount == 2 && ptotal == 9 && pbooks != NULL,
               "public list books and total");
        if (pcount == 2 && pbooks) {
            expect(pbooks[0].id == 41 &&
                       strcmp(pbooks[0].title, "Public Book") == 0,
                   "public book title");
            expect(pbooks[0].is_public == 1, "public book flag");
            expect(pbooks[1].id == 42, "public second book");
        }
        lr_api_public_free(pe);
        lr_api_books_free(pbooks);

        err[0] = '\0';
        expect(lr_api_public_list(&net, "missing", NULL, NULL, NULL, 0, 0,
                                  NULL, NULL, &pbooks, &pcount, &ptotal, err,
                                  sizeof(err)) != 0,
               "public list error");
        expect(strstr(err, "bad lib") != NULL,
               "public list error shows server text");
        expect(pbooks == NULL && pcount == 0 && ptotal == 0,
               "failed public list clears outputs");
    }

    /* ---- P2: notes / highlights ---------------------------------------- */
    {
        lr_note *notes = NULL;
        int nn = -1;
        lr_note nt;
        lr_note saved;

        err[0] = '\0';
        expect(lr_api_notes(&net, 11, &notes, &nn, err, sizeof(err)) == 0,
               "notes get");
        expect(strcmp(srv.method, "GET") == 0 &&
                   strcmp(srv.path, "/api/notes/11") == 0,
               "notes get request");
        expect(nn == 2 && notes != NULL, "two notes");
        if (nn == 2 && notes) {
            expect(notes[0].id == 901 && notes[0].book_id == 11,
                   "note id and book");
            expect(notes[0].chapter_index == 2, "note chapter");
            expect(strcmp(notes[0].text_content, "你好世界") == 0,
                   "note text utf8");
            expect(strcmp(notes[0].note_content, "感想") == 0,
                   "note content utf8");
            expect(strcmp(notes[0].style, "underline") == 0, "note style");
            expect(strcmp(notes[0].color, "blue") == 0, "note color");
            expect(notes[0].range_start == 1, "note range_start");
            expect(notes[0].created_at == 1700000300L, "note created_at");
            expect(notes[1].id == 902 && notes[1].note_content[0] == '\0',
                   "second note empty content");
            expect(strcmp(notes[1].style, "highlight") == 0,
                   "missing style defaults to highlight");
            expect(strcmp(notes[1].color, "yellow") == 0,
                   "missing color defaults to yellow");
        }
        lr_api_notes_free(notes);
        notes = NULL;

        notes = (lr_note *)1;
        nn = 99;
        err[0] = '\0';
        expect(lr_api_notes(&net, 12, &notes, &nn, err, sizeof(err)) == 0,
               "empty notes list is success");
        expect(notes == NULL && nn == 0, "empty notes clears outputs");

        err[0] = '\0';
        expect(lr_api_notes(&net, 13, &notes, &nn, err, sizeof(err)) != 0,
               "notes 401 fails");
        expect(strstr(err, "过期") != NULL,
               "notes 401 mentions expired login");
        expect(notes == NULL && nn == 0, "failed notes clears outputs");

        err[0] = '\0';
        expect(lr_api_notes(&net, 14, &notes, &nn, err, sizeof(err)) != 0,
               "malformed notes reply fails");
        expect(strstr(err, "格式") != NULL, "malformed notes message");

        memset(&nt, 0, sizeof(nt));
        nt.book_id = 11;
        nt.chapter_index = 2;
        snprintf(nt.text_content, sizeof(nt.text_content), "%s",
                 "你好 \"quoted\" 世界");
        snprintf(nt.note_content, sizeof(nt.note_content), "%s", "my note");
        snprintf(nt.style, sizeof(nt.style), "%s", "underline");
        snprintf(nt.color, sizeof(nt.color), "%s", "yellow");
        nt.range_start = 3;
        memset(&saved, 0, sizeof(saved));
        err[0] = '\0';
        expect(lr_api_note_add(&net, &nt, &saved, err, sizeof(err)) == 0,
               "note add");
        expect(strcmp(srv.method, "POST") == 0 &&
                   strcmp(srv.path, "/api/notes") == 0,
               "note add request");
        expect(strstr(srv.body, "\"bookId\":11") != NULL &&
                   strstr(srv.body, "\"chapterIndex\":2") != NULL,
               "note add body ids");
        expect(strstr(srv.body,
                      "\"textContent\":\"你好 \\\"quoted\\\" 世界\"") != NULL,
               "note add body escapes text");
        expect(strstr(srv.body, "\"rangeStart\":3") != NULL &&
                   strstr(srv.body, "\"noteContent\":\"my note\"") != NULL,
               "note add body content");
        expect(strstr(srv.body, "\"style\":\"underline\"") != NULL &&
                   strstr(srv.body, "\"color\":\"yellow\"") != NULL,
               "note add body style and color");
        expect(saved.id == 901, "note add fills id from reply");
        expect(saved.book_id == 11 && saved.chapter_index == 2,
               "note add keeps ids");
        expect(strcmp(saved.text_content, "你好") == 0,
               "note add takes text from reply");
        expect(strcmp(saved.note_content, "server note") == 0,
               "note add takes content from reply");
        expect(strcmp(saved.style, "underline") == 0 &&
                   strcmp(saved.color, "blue") == 0,
               "note add takes style and color from reply");
        expect(saved.range_start == 4, "note add takes range_start from reply");

        nt.book_id = 12;
        memset(&saved, 0, sizeof(saved));
        err[0] = '\0';
        expect(lr_api_note_add(&net, &nt, &saved, err, sizeof(err)) != 0,
               "note add error");
        expect(strstr(err, "text too long") != NULL,
               "note add error shows server text");

        err[0] = '\0';
        expect(lr_api_note_update(&net, 901, "wavy", NULL, err,
                                  sizeof(err)) == 0,
               "note update style");
        expect(strcmp(srv.method, "PUT") == 0 &&
                   strcmp(srv.path, "/api/notes/901") == 0,
               "note update request");
        expect(strcmp(srv.body, "{\"style\":\"wavy\"}") == 0,
               "note update style body only");

        err[0] = '\0';
        expect(lr_api_note_update(&net, 901, "highlight", "新笔记 \"q\"", err,
                                  sizeof(err)) == 0,
               "note update style and content");
        expect(strcmp(srv.body,
                      "{\"style\":\"highlight\",\"noteContent\":\"新笔记 "
                      "\\\"q\\\"\"}") == 0,
               "note update both body");

        expect(lr_api_note_update(&net, 901, NULL, NULL, err, sizeof(err)) !=
                   0,
               "note update nothing rejected");

        err[0] = '\0';
        expect(lr_api_note_update(&net, 777, NULL, "x", err, sizeof(err)) != 0,
               "note update error");
        expect(strstr(err, "style invalid") != NULL,
               "note update error shows server text");

        err[0] = '\0';
        expect(lr_api_note_delete(&net, 901, err, sizeof(err)) == 0,
               "note delete");
        expect(strcmp(srv.method, "DELETE") == 0 &&
                   strcmp(srv.path, "/api/notes/901") == 0,
               "note delete request");

        err[0] = '\0';
        expect(lr_api_note_delete(&net, 999, err, sizeof(err)) != 0,
               "note delete missing fails");
        expect(strstr(err, "note not found") != NULL,
               "note delete error shows server text");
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
