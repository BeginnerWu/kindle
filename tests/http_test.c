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
    char range[64];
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
    s->range[0] = '\0';
    s->body[0] = '\0';

    if (sscanf(buf, "%15s %255s", s->method, s->path) != 2) {
        return;
    }
    {
        const char *a = strstr(buf, "Authorization: ");
        const char *c = strstr(buf, "Content-Type: ");
        const char *l = strstr(buf, "Content-Length: ");
        const char *g = strstr(buf, "Range: ");

        if (a && a < buf + head) {
            /* "Bearer <token>" contains a space, so %s would stop early. */
            sscanf(a + 15, "%127[^\r\n]", s->auth);
        }
        if (c && c < buf + head) {
            sscanf(c + 14, "%63s", s->ctype);
        }
        if (g && g < buf + head) {
            sscanf(g + 7, "%63[^\r\n]", s->range);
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

        if (strstr(s->path, "/pdfignore")) {
            char b[100];
            int i;

            for (i = 0; i < 100; i++) {
                b[i] = (char)i;
            }
            reply(cfd, 200, "application/pdf", b, 100, NULL);
        } else if (strstr(s->path, "/pdf")) {
            char b[100];
            long start = -1;
            int i;

            for (i = 0; i < 100; i++) {
                b[i] = (char)i;
            }
            if (sscanf(s->range, "bytes=%ld-", &start) == 1 && start >= 0 &&
                start < 100) {
                char h[160];

                snprintf(h, sizeof(h),
                         "Accept-Ranges: bytes\r\nContent-Range: bytes %ld-99/100\r\n",
                         start);
                reply(cfd, 206, "application/pdf", b + start,
                      (size_t)(100 - start), h);
            } else {
                reply(cfd, 200, "application/pdf", b, 100,
                      "Accept-Ranges: bytes\r\n");
            }
        } else if (strstr(s->path, "/json")) {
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

typedef struct {
    int fd;
    int port;
    int connections;
} fake_proxy;

/* Minimal HTTP CONNECT proxy: accepts one tunnel to 127.0.0.1:<port> and
 * relays bytes both ways until the server closes. */
static void *proxy_main(void *arg)
{
    fake_proxy *p = (fake_proxy *)arg;
    struct pollfd pfd;
    int cfd;
    int tfd;
    char buf[1024];
    size_t len = 0;
    char authority[128];
    char *colon;
    int tport;
    struct sockaddr_in addr;
    int client_open = 1;
    int target_open = 1;

    pfd.fd = p->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 5000) <= 0) {
        return NULL;
    }
    cfd = accept(p->fd, NULL, NULL);
    if (cfd < 0) {
        return NULL;
    }
    p->connections++;
    while (len + 1 < sizeof(buf)) {
        ssize_t r = recv(cfd, buf + len, 1, 0);

        if (r <= 0) {
            close(cfd);
            return NULL;
        }
        len++;
        buf[len] = '\0';
        if (len >= 4 && memcmp(buf + len - 4, "\r\n\r\n", 4) == 0) {
            break;
        }
    }
    authority[0] = '\0';
    if (sscanf(buf, "CONNECT %127s", authority) != 1) {
        close(cfd);
        return NULL;
    }
    colon = strrchr(authority, ':');
    if (!colon) {
        close(cfd);
        return NULL;
    }
    tport = atoi(colon + 1);
    tfd = socket(AF_INET, SOCK_STREAM, 0);
    if (tfd < 0) {
        close(cfd);
        return NULL;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((unsigned short)tport);
    if (connect(tfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(tfd);
        close(cfd);
        return NULL;
    }
    send_all(cfd, "HTTP/1.1 200 Connection established\r\n\r\n", 39);
    while (client_open || target_open) {
        struct pollfd fds[2];
        int rc;

        fds[0].fd = client_open ? cfd : -1;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = target_open ? tfd : -1;
        fds[1].events = POLLIN;
        fds[1].revents = 0;
        rc = poll(fds, 2, 5000);
        if (rc <= 0) {
            break;
        }
        if (fds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t r = recv(cfd, buf, sizeof(buf), 0);

            if (r <= 0) {
                client_open = 0;
            } else if (target_open) {
                send_all(tfd, buf, (size_t)r);
            }
        }
        if (fds[1].revents & (POLLIN | POLLHUP)) {
            ssize_t r = recv(tfd, buf, sizeof(buf), 0);

            if (r <= 0) {
                target_open = 0;
            } else if (client_open) {
                send_all(cfd, buf, (size_t)r);
            }
        }
    }
    close(tfd);
    close(cfd);
    return NULL;
}

static int start_proxy(fake_proxy *p, pthread_t *th)
{
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int one = 1;

    memset(p, 0, sizeof(*p));
    p->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (p->fd < 0) {
        return -1;
    }
    setsockopt(p->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(p->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(p->fd, 4) != 0 ||
        getsockname(p->fd, (struct sockaddr *)&addr, &alen) != 0) {
        return -1;
    }
    p->port = (int)ntohs(addr.sin_port);
    if (pthread_create(th, NULL, proxy_main, p) != 0) {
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
    fake_proxy proxy;
    pthread_t th;
    pthread_t pth;
    char server[64];
    char proxy_url[64];
    lr_net net;
    lr_http r;
    char err[256];
    int ok;

    test_url_parse();

    if (start_server(&srv, &th, 14) != 0) {
        printf("http_test: cannot start the local server\n");
        return 1;
    }
    if (start_proxy(&proxy, &pth) != 0) {
        printf("http_test: cannot start the local proxy\n");
        return 1;
    }
    snprintf(server, sizeof(server), "127.0.0.1:%d", srv.port);
    snprintf(proxy_url, sizeof(proxy_url), "http://127.0.0.1:%d", proxy.port);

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

    /* Request through an HTTP CONNECT proxy: the tunnel carries the same HTTP
     * bytes, and TLS (when used) still runs end to end with the target host. */
    {
        lr_net pnet;

        expect(lr_net_init(&pnet, server, "tok123", 2, 5) == 0,
               "proxy net init");
        lr_net_set_proxy(&pnet, proxy_url);
        ok = lr_http_do(&pnet, "GET", "/json", NULL, NULL, &r, err,
                        sizeof(err)) == 0;
        expect(ok && r.status == 200 && strstr(r.body, "\"ok\":true") != NULL,
               "request travels through CONNECT proxy");
        expect(proxy.connections == 1, "proxy was used once");
        if (ok) {
            lr_http_free(&r);
        }
    }

    /* Streaming download: full body, Range resume, Range ignored, 404. */
    {
        const char *path = "lr_http_test_dl.tmp";
        long written = -1;
        long total = -1;
        unsigned char buf[120];
        FILE *f;
        size_t n;
        int i;

        remove(path);
        expect(lr_http_download(&net, "/pdf", 0, path, &written, &total, NULL,
                                NULL, err, sizeof(err)) == 0,
               "download full");
        expect(written == 100 && total == 100, "download sizes");
        f = fopen(path, "rb");
        n = f ? fread(buf, 1, sizeof(buf), f) : 0;
        if (f) {
            fclose(f);
        }
        expect(n == 100 && buf[0] == 0 && buf[99] == 99,
               "download full content");

        /* Pretend a previous run stopped after 40 bytes. */
        f = fopen(path, "wb");
        if (f) {
            for (i = 0; i < 40; i++) {
                fputc(i, f);
            }
            fclose(f);
        }
        written = -1;
        total = -1;
        expect(lr_http_download(&net, "/pdf", 40, path, &written, &total, NULL,
                                NULL, err, sizeof(err)) == 0,
               "download resume");
        expect(written == 100 && total == 100, "resume sizes");
        f = fopen(path, "rb");
        n = f ? fread(buf, 1, sizeof(buf), f) : 0;
        if (f) {
            fclose(f);
        }
        expect(n == 100 && buf[40] == 40 && buf[99] == 99,
               "resume content completes the file");

        /* Server ignores Range: answer is 200, so the file restarts. */
        f = fopen(path, "wb");
        if (f) {
            for (i = 0; i < 40; i++) {
                fputc(0x55, f);
            }
            fclose(f);
        }
        written = -1;
        total = -1;
        expect(lr_http_download(&net, "/pdfignore", 40, path, &written, &total,
                                NULL, NULL, err, sizeof(err)) == 0,
               "download after ignored range");
        expect(written == 100 && total == 100, "ignored range sizes");
        f = fopen(path, "rb");
        n = f ? fread(buf, 1, sizeof(buf), f) : 0;
        if (f) {
            fclose(f);
        }
        expect(n == 100 && buf[0] == 0 && buf[99] == 99,
               "ignored range restarts from zero");

        expect(lr_http_download(&net, "/missing", 0, path, &written, &total,
                                NULL, NULL, err, sizeof(err)) != 0,
               "HTTP 404 fails the download");
        remove(path);
    }

    /* https URLs parse with TLS enabled and the default 443 port. */
    {
        lr_net snet;

        expect(lr_net_init(&snet, "https://example.test", "", 1, 1) == 0,
               "https init parses");
        expect(snet.u.tls == 1 && snet.u.port == 443,
               "https URL enables TLS");
        lr_net_set_tls(&snet, 0, "");
        lr_net_set_tls(&snet, 1, "/tmp/ca.pem");
        expect(snet.insecure_tls == 1 &&
                   strcmp(snet.tls_ca, "/tmp/ca.pem") == 0,
               "TLS policy settings");
    }

    pthread_join(th, NULL);
    pthread_join(pth, NULL);

    if (g_fail) {
        printf("http_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("http_test: ok\n");
    return 0;
}
