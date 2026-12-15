/*
 * http_test.c — exercises the real socket path against a throwaway HTTP
 * server on 127.0.0.1, so framing bugs (content-length, chunked, 204, EOF,
 * request headers) fail here instead of on the Kindle.
 */

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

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
    char path[256];
    char auth[128];
    char ctype[64];
    char body[512];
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

static void reply(int fd, int status, const char *ctype, const char *body,
                  size_t len, const char *extra)
{
    char head[512];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d X\r\nContent-Type: %s\r\n"
                     "Content-Length: %lu\r\n%sConnection: close\r\n\r\n",
                     status, ctype ? ctype : "text/plain",
                     (unsigned long)len, extra ? extra : "");

    send_all(fd, head, (size_t)n);
    if (len) {
        send_all(fd, body, len);
    }
}

static void reply_chunked(int fd, const char *body)
{
    size_t len = strlen(body);
    size_t step = len / 3 + 1;
    size_t off = 0;

    const char *h = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                    "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";

    send_all(fd, h, strlen(h));
    while (off < len) {
        size_t n = len - off < step ? len - off : step;
        char line[64];
        int k = snprintf(line, sizeof(line), "%lx\r\n", (unsigned long)n);

        send_all(fd, line, (size_t)k);
        send_all(fd, body + off, n);
        send_all(fd, "\r\n", 2);
        off += n;
    }
    send_all(fd, "0\r\n\r\n", 5);
}

static void read_request(fake_server *s, int fd)
{
    char buf[8192];
    size_t len = 0;
    size_t head = 0;
    long clen = 0;
    const char *p;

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
    if (head == 0) {
        return;
    }

    s->method[0] = '\0';
    s->path[0] = '\0';
    s->auth[0] = '\0';
    s->ctype[0] = '\0';
    s->body[0] = '\0';

    if (sscanf(buf, "%15s %255s", s->method, s->path) != 2) {
        return;
    }
    {
        const char *a = strstr(buf, "Authorization: ");
        const char *c = strstr(buf, "Content-Type: ");
        const char *l = strstr(buf, "Content-Length: ");

        if (a && a < buf + head) {
            /* "Bearer <token>" contains a space, so %s would stop early. */
            sscanf(a + 15, "%127[^\r\n]", s->auth);
        }
        if (c && c < buf + head) {
            sscanf(c + 14, "%63s", s->ctype);
        }
        if (l && l < buf + head) {
            clen = strtol(l + 16, NULL, 10);
        }
    }
    if (clen > 0) {
        size_t want = (size_t)clen;
        size_t have = len - head;

        if (want > sizeof(s->body) - 1) {
            want = sizeof(s->body) - 1;
        }
        if (have > want) {
            have = want;
        }
        /* Headers and body often arrive in the same recv: copy what is
         * already buffered before reading the rest. */
        memcpy(s->body, buf + head, have);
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

static void *server_main(void *arg)
{
    fake_server *s = (fake_server *)arg;

    while (s->served < s->requests) {
        struct pollfd pfd;
        int cfd;
        int rc;

        pfd.fd = s->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        rc = poll(&pfd, 1, 5000);
        if (rc <= 0) {
            return NULL;
        }
        cfd = accept(s->fd, NULL, NULL);
        if (cfd < 0) {
            continue;
        }
        s->served++;
        read_request(s, cfd);

        if (strstr(s->path, "/json")) {
            const char *b = "{\"ok\":true,\"title\":\"\xe4\xb8\xad\xe6\x96\x87\"}";

            reply(cfd, 200, "application/json", b, strlen(b), NULL);
        } else if (strstr(s->path, "/exposed")) {
            /* What the real server sends (Node/Express shape): a header that
             * lists "Content-Length" as a comma-separated value BEFORE the
             * actual Content-Length field. Reading the first substring match
             * gave 0 and made every response look empty. */
            const char *b = "{\"token\":\"tok-abc\"}";
            char h[512];
            int hn = snprintf(h, sizeof(h),
                "HTTP/1.1 200 OK\r\n"
                "X-Frame-Options: SAMEORIGIN\r\n"
                "Vary: Origin, Accept-Encoding\r\n"
                "Access-Control-Expose-Headers: Accept-Ranges,Content-Range,"
                "Content-Length,Content-Disposition\r\n"
                "Content-Type: application/json; charset=utf-8\r\n"
                "Content-Length: %lu\r\n"
                "Connection: close\r\n\r\n",
                (unsigned long)strlen(b));

            send_all(cfd, h, (size_t)hn);
            send_all(cfd, b, strlen(b));
        } else if (strstr(s->path, "/chunked")) {
            reply_chunked(cfd, "data: {\"type\":\"progress\"}\n\n"
                               "data: {\"type\":\"complete\"}\n\n");
        } else if (strstr(s->path, "/echo")) {
            char b[1024];
            int n = snprintf(b, sizeof(b),
                             "method=%s\npath=%s\nauth=%s\nctype=%s\nbody=%s",
                             s->method, s->path, s->auth, s->ctype, s->body);

            reply(cfd, 200, "text/plain", b, (size_t)n, NULL);
        } else if (strstr(s->path, "/missing")) {
            const char *b = "nope";

            reply(cfd, 404, "application/json", b, strlen(b), NULL);
        } else if (strstr(s->path, "/nocontent")) {
            reply(cfd, 204, NULL, NULL, 0, NULL);
        } else if (strstr(s->path, "/big")) {
            char *b = lr_xmalloc(5000);

            memset(b, 'x', 5000);
            reply(cfd, 200, "text/plain", b, 5000, NULL);
            free(b);
        } else if (strstr(s->path, "/close")) {
            const char *h = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                            "Connection: close\r\n\r\n";

            send_all(cfd, h, strlen(h));
            send_all(cfd, "until-eof", 9);
        } else {
            const char *b = "unknown";

            reply(cfd, 500, "text/plain", b, strlen(b), NULL);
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
        listen(s->fd, 8) != 0) {
        return -1;
    }
    if (getsockname(s->fd, (struct sockaddr *)&addr, &alen) != 0) {
        return -1;
    }
    s->port = (int)ntohs(addr.sin_port);
    s->requests = requests;
    s->served = 0;
    if (pthread_create(th, NULL, server_main, s) != 0) {
        return -1;
    }
    return 0;
}

static void test_url_parse(void)
{
    lr_url u;

    expect(lr_url_parse("192.168.32.10:58082", &u) == 0, "bare host:port");
    expect(u.tls == 0 && u.port == 58082, "bare host:port fields");
    expect(strcmp(u.host, "192.168.32.10") == 0, "bare host");
    expect(strcmp(u.path, "/") == 0, "bare path");

    expect(lr_url_parse("http://h:8000/api/", &u) == 0, "http url");
    expect(strcmp(u.host, "h") == 0 && u.port == 8000, "http host/port");
    expect(strcmp(u.path, "/api/") == 0, "http path prefix");

    expect(lr_url_parse("https://h", &u) == 0 && u.tls == 1 && u.port == 443,
           "https defaults");

    expect(lr_url_parse("[::1]:80", &u) == 0, "ipv6 literal");
    expect(strcmp(u.host, "::1") == 0 && u.port == 80, "ipv6 fields");

    expect(lr_url_parse("", &u) != 0, "empty is rejected");
    expect(lr_url_parse(":80", &u) != 0, "missing host is rejected");
    expect(lr_url_parse("http://h:99999", &u) != 0, "bad port is rejected");
}

int main(void)
{
    fake_server srv;
    pthread_t th;
    char server[64];
    lr_net net;
    lr_http r;
    char err[256];
    int ok;

    test_url_parse();

    if (start_server(&srv, &th, 9) != 0) {
        printf("http_test: cannot start the local server\n");
        return 1;
    }
    snprintf(server, sizeof(server), "127.0.0.1:%d", srv.port);

    expect(lr_net_init(&net, server, "tok123", 2, 5) == 0, "net init");

    ok = lr_http_do(&net, "GET", "/json", NULL, NULL, &r, err, sizeof(err)) == 0;
    expect(ok, "GET /json");
    if (ok) {
        expect(r.status == 200, "200 status");
        expect(r.len == strlen(r.body), "length matches the body");
        expect(strstr(r.body, "\"ok\":true") != NULL, "json body");
        expect(strstr(r.body, "\xe4\xb8\xad\xe6\x96\x87") != NULL,
               "utf-8 body survives");
        lr_http_free(&r);
    }

    ok = lr_http_do(&net, "POST", "/echo", "{\"a\":1}", "application/json", &r,
                    err, sizeof(err)) == 0;
    expect(ok, "POST /echo");
    if (ok) {
        expect(strstr(r.body, "method=POST") != NULL, "method sent");
        expect(strstr(r.body, "path=/echo") != NULL, "path sent");
        expect(strstr(r.body, "auth=Bearer tok123") != NULL, "bearer sent");
        if (!strstr(r.body, "auth=Bearer tok123")) {
            printf("echo response: [%s]\n", r.body);
        }
        expect(strstr(r.body, "ctype=application/json") != NULL,
               "content type sent");
        expect(strstr(r.body, "body={\"a\":1}") != NULL, "body sent");
        lr_http_free(&r);
    }

    ok = lr_http_do(&net, "GET", "/chunked", NULL, NULL, &r, err, sizeof(err)) ==
         0;
    expect(ok, "GET /chunked");
    if (ok) {
        expect(strstr(r.body, "data: {\"type\":\"progress\"}") != NULL,
               "chunked body decoded");
        expect(strstr(r.body, "data: {\"type\":\"complete\"}") != NULL,
               "last chunk decoded");
        lr_http_free(&r);
    }

    ok = lr_http_do(&net, "GET", "/missing", NULL, NULL, &r, err, sizeof(err)) ==
         0;
    expect(ok && r.status == 404, "404 is a response, not an error");
    if (ok) {
        lr_http_free(&r);
    }

    ok = lr_http_do(&net, "GET", "/nocontent", NULL, NULL, &r, err,
                    sizeof(err)) == 0;
    expect(ok && r.status == 204 && r.len == 0, "204 has an empty body");
    if (ok) {
        lr_http_free(&r);
    }

    ok = lr_http_do(&net, "GET", "/big", NULL, NULL, &r, err, sizeof(err)) == 0;
    expect(ok && r.len == 5000, "content-length body");
    if (ok) {
        lr_http_free(&r);
    }

    /* The real server lists "Content-Length" inside an exposed-headers header
     * before the real field. Matching the substring read 0, so the body was
     * dropped and login reported "200, 0 bytes, no token". */
    ok = lr_http_do(&net, "GET", "/exposed", NULL, NULL, &r, err,
                    sizeof(err)) == 0;
    expect(ok && r.status == 200, "exposed-headers response arrives");
    if (ok) {
        expect(r.len > 0 && strstr(r.body, "tok-abc") != NULL,
               "content-length found past the exposed-headers list");
        lr_http_free(&r);
    }

    ok = lr_http_do(&net, "GET", "/close", NULL, NULL, &r, err, sizeof(err)) ==
         0;
    expect(ok && r.len == 9 && strcmp(r.body, "until-eof") == 0,
           "body read until close");
    if (ok) {
        lr_http_free(&r);
    }

    /* A server string with a path prefix: requests are appended to it. */
    {
        char prefixed[80];
        lr_net pnet;

        snprintf(prefixed, sizeof(prefixed), "http://%s/api", server);
        expect(lr_net_init(&pnet, prefixed, "", 2, 5) == 0, "prefixed init");
        ok = lr_http_do(&pnet, "GET", "/json", NULL, NULL, &r, err,
                        sizeof(err)) == 0;
        expect(ok && r.status == 200, "prefixed request reaches /api/json");
        if (ok) {
            lr_http_free(&r);
        }
    }

    /* https must fail loudly rather than speak plain text to a TLS port. */
    {
        lr_net snet;

        expect(lr_net_init(&snet, "https://example.test", "", 1, 1) == 0,
               "https init parses");
        expect(lr_http_do(&snet, "GET", "/", NULL, NULL, &r, err,
                          sizeof(err)) != 0,
               "https is refused with an error");
        expect(strstr(err, "https") != NULL, "error names https");
    }

    pthread_join(th, NULL);

    if (g_fail) {
        printf("http_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("http_test: ok\n");
    return 0;
}
