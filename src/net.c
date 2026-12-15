#include "net.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* The Kindle's libc has no memmem and no strncasecmp guarantee; both are
 * trivial here and keep the code identical between host and device. */

static int starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) {
            return 0;
        }
        s++;
        prefix++;
    }
    return 1;
}

static int find_bytes(const char *b, size_t n, const char *needle, size_t *at)
{
    size_t k = strlen(needle);
    size_t i;

    if (k == 0 || n < k) {
        return 0;
    }
    for (i = 0; i + k <= n; i++) {
        if (memcmp(b + i, needle, k) == 0) {
            *at = i;
            return 1;
        }
    }
    return 0;
}

int lr_url_parse(const char *s, lr_url *u)
{
    const char *p = s;

    memset(u, 0, sizeof(*u));
    u->port = 80;

    if (!s || !*s) {
        return -1;
    }
    if (starts_with_ci(p, "https://")) {
        u->tls = 1;
        u->port = 443;
        p += 8;
    } else if (starts_with_ci(p, "http://")) {
        p += 7;
    }

    if (*p == '[') { /* [v6]:port */
        const char *close = strchr(p + 1, ']');
        size_t n;

        if (!close) {
            return -1;
        }
        n = (size_t)(close - p - 1);
        if (n == 0 || n >= sizeof(u->host)) {
            return -1;
        }
        memcpy(u->host, p + 1, n);
        u->host[n] = '\0';
        p = close + 1;
    } else {
        size_t n = 0;

        while (p[n] && p[n] != ':' && p[n] != '/' && p[n] != '?') {
            if (n + 1 >= sizeof(u->host)) {
                return -1;
            }
            u->host[n] = p[n];
            n++;
        }
        u->host[n] = '\0';
        p += n;
        if (u->host[0] == '\0') {
            return -1;
        }
    }

    if (*p == ':') {
        int port = 0;
        int digits = 0;

        p++;
        while (*p >= '0' && *p <= '9') {
            port = port * 10 + (*p - '0');
            digits++;
            if (port > 65535) {
                return -1;
            }
            p++;
        }
        if (digits == 0 || port == 0) {
            return -1;
        }
        u->port = port;
    }

    if (*p == '\0') {
        strcpy(u->path, "/");
    } else if (*p == '/') {
        if (strlen(p) >= sizeof(u->path)) {
            return -1;
        }
        strcpy(u->path, p);
    } else {
        /* A bare "host:port?x" would be odd; treat the rest as the path. */
        if (strlen(p) + 2 > sizeof(u->path)) {
            return -1;
        }
        u->path[0] = '/';
        strcpy(u->path + 1, p);
    }
    return 0;
}

void lr_url_encode(lr_buf *out, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";

    if (!s) {
        return;
    }
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;

        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
            c == '~') {
            lr_buf_addc(out, (char)c);
        } else {
            lr_buf_addc(out, '%');
            lr_buf_addc(out, hex[c >> 4]);
            lr_buf_addc(out, hex[c & 0x0F]);
        }
    }
}

int lr_net_init(lr_net *n, const char *server, const char *token,
                int connect_timeout, int read_timeout)
{
    memset(n, 0, sizeof(*n));

    if (lr_url_parse(server, &n->u) != 0) {
        return -1;
    }
    if (token) {
        snprintf(n->token, sizeof(n->token), "%s", token);
    }
    /* "http://host:port/api/" and "http://host:port/" both occur in configs;
     * requests already start with '/', so trimming avoids "//api". */
    {
        size_t len = strlen(n->u.path);

        while (len > 1 && n->u.path[len - 1] == '/') {
            n->u.path[--len] = '\0';
        }
    }
    if (connect_timeout <= 0) {
        connect_timeout = 10;
    }
    if (read_timeout <= 0) {
        read_timeout = 30;
    }
    n->connect_timeout = connect_timeout;
    n->read_timeout = read_timeout;
    snprintf(n->base, sizeof(n->base), "%s://%s:%d", n->u.tls ? "https" : "http",
             n->u.host, n->u.port);
    return 0;
}

void lr_http_free(lr_http *r)
{
    if (!r) {
        return;
    }
    free(r->body);
    r->body = NULL;
    r->len = 0;
    r->status = 0;
}

/* ---- transport --------------------------------------------------------- */

static int set_timeouts(int fd, int seconds)
{
    struct timeval tv;

    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return -1;
    }
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0 ? -1 : 0;
}

static int connect_to(const lr_url *u, int timeout_s, char *err, size_t cap)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char port[16];
    int fd = -1;
    int rc;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port, sizeof(port), "%d", u->port);

    rc = getaddrinfo(u->host, port, &hints, &res);
    if (rc != 0) {
        snprintf(err, cap, "cannot resolve %s: %s", u->host,
                 rc == EAI_SYSTEM ? strerror(errno) : "lookup failed");
        return -1;
    }

    for (ai = res; ai; ai = ai->ai_next) {
        int flags;
        int soerr = 0;
        socklen_t slen = sizeof(soerr);
        struct pollfd pfd;

        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }

        /* Non-blocking connect so the timeout is ours, not the kernel's. */
        flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc != 0 && errno != EINPROGRESS) {
            close(fd);
            fd = -1;
            continue;
        }
        if (rc != 0) {
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            rc = poll(&pfd, 1, timeout_s * 1000);
            if (rc <= 0 ||
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0 ||
                soerr != 0) {
                close(fd);
                fd = -1;
                continue;
            }
        }
        fcntl(fd, F_SETFL, flags);
        lr_log("net: connected to %s:%s", u->host, port);
        break;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        snprintf(err, cap, "cannot connect to %s:%d", u->host, u->port);
        return -1;
    }
    if (set_timeouts(fd, timeout_s) != 0) {
        snprintf(err, cap, "cannot set socket timeouts");
        close(fd);
        return -1;
    }
    return fd;
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(fd, p, n, 0);

        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* ---- response parsing -------------------------------------------------- */

/* Finds header field `name` (case-insensitive) and returns a pointer to its
 * value inside [b, b+n), or NULL. A field name only matches at the start of a
 * header line. That matters in practice: the real server sends
 *
 *   Access-Control-Expose-Headers: Accept-Ranges,Content-Range,Content-Length,...
 *   ...
 *   Content-Length: 274
 *
 * A substring search found "Content-Length" inside that exposed-headers list
 * (followed by a comma, not a colon), read its value as 0, and every response
 * on the device looked like a 200 with an empty body. */
static const char *header_value(const char *b, size_t n, const char *name)
{
    size_t nlen = strlen(name);
    size_t i = 0;

    /* Skip the status line. */
    while (i < n && b[i] != '\n') {
        i++;
    }
    while (i < n) {
        size_t start = i + 1;
        size_t end = start;
        size_t len;
        size_t k;

        while (end < n && b[end] != '\n') {
            end++;
        }
        len = end - start;
        if (len > 0 && b[start + len - 1] == '\r') {
            len--;
        }
        if (len == 0) {
            break; /* the empty line ends the header block */
        }
        if (len > nlen && b[start + nlen] == ':') {
            for (k = 0; k < nlen; k++) {
                if (tolower((unsigned char)b[start + k]) !=
                    tolower((unsigned char)name[k])) {
                    break;
                }
            }
            if (k == nlen) {
                size_t v = start + nlen + 1;

                while (v < start + len &&
                       (b[v] == ' ' || b[v] == '\t')) {
                    v++;
                }
                return b + v;
            }
        }
        i = end;
    }
    return NULL;
}

static long header_long(const char *b, size_t n, const char *name, int *found)
{
    const char *v = header_value(b, n, name);

    *found = v != NULL;
    return v ? strtol(v, NULL, 10) : 0;
}

static int header_has(const char *b, size_t n, const char *name,
                      const char *value)
{
    const char *v = header_value(b, n, name);
    size_t vl = strlen(value);

    if (!v || (size_t)(b + n - v) < vl) {
        return 0;
    }
    return starts_with_ci(v, value);
}

/* Walks the chunked framing. Returns 1 when the whole body is present. */
static int chunked_complete(const char *b, size_t n, size_t off)
{
    size_t p = off;

    for (;;) {
        size_t crlf;
        size_t i;
        unsigned long size = 0;
        int digits = 0;

        for (crlf = p; crlf < n; crlf++) {
            if (b[crlf] == '\r' && crlf + 1 < n && b[crlf + 1] == '\n') {
                break;
            }
        }
        if (crlf >= n) {
            return 0;
        }
        for (i = p; i < crlf; i++) {
            int c = (unsigned char)b[i];

            if (c == ';') {
                break;
            }
            if (c >= '0' && c <= '9') {
                size = size * 16 + (unsigned long)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                size = size * 16 + (unsigned long)(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                size = size * 16 + (unsigned long)(c - 'A' + 10);
            } else if (c == ' ' || c == '\t') {
                continue;
            } else {
                return 0;
            }
            digits = 1;
        }
        if (!digits) {
            return 0;
        }
        p = crlf + 2;

        if (size == 0) {
            /* End of body: either the final CRLF or trailer headers. */
            if (p + 2 <= n && b[p] == '\r' && b[p + 1] == '\n') {
                return 1;
            }
            {
                size_t tail;

                return find_bytes(b + p, n - p, "\r\n\r\n", &tail);
            }
        }
        if (size > n || n - p < size + 2) {
            return 0;
        }
        p += size + 2;
    }
}

static int chunked_decode(const char *b, size_t n, size_t off, lr_buf *out)
{
    size_t p = off;

    for (;;) {
        size_t crlf;
        unsigned long size = 0;
        int digits = 0;
        size_t i;

        for (crlf = p; crlf < n; crlf++) {
            if (b[crlf] == '\r' && crlf + 1 < n && b[crlf + 1] == '\n') {
                break;
            }
        }
        if (crlf >= n) {
            return -1;
        }
        for (i = p; i < crlf; i++) {
            int c = (unsigned char)b[i];

            if (c == ';') {
                break;
            }
            if (c >= '0' && c <= '9') {
                size = size * 16 + (unsigned long)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                size = size * 16 + (unsigned long)(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                size = size * 16 + (unsigned long)(c - 'A' + 10);
            } else if (c == ' ' || c == '\t') {
                continue;
            } else {
                return -1;
            }
            digits = 1;
        }
        if (!digits) {
            return -1;
        }
        p = crlf + 2;
        if (size == 0) {
            return 0;
        }
        if (size > n || n - p < size) {
            return -1;
        }
        lr_buf_add(out, b + p, (size_t)size);
        p += (size_t)size;
        if (p + 2 <= n && b[p] == '\r' && b[p + 1] == '\n') {
            p += 2;
        }
    }
}

int lr_http_do(lr_net *n, const char *method, const char *path,
               const char *body, const char *ctype,
               lr_http *out, char *err, size_t cap)
{
    lr_buf req;
    lr_buf raw;
    char *full = NULL;
    size_t full_len;
    int fd = -1;
    int rc = -1;
    int head_end = -1;
    long content_length = -1;
    int chunked = 0;
    int clen_found = 0;
    int status = 0;
    size_t body_off = 0;

    memset(out, 0, sizeof(*out));
    if (!n || !method || !path) {
        snprintf(err, cap, "bad request");
        return -1;
    }
    if (n->u.tls) {
        snprintf(err, cap,
                 "https is not supported yet; use http://host:port on the LAN");
        return -1;
    }

    fd = connect_to(&n->u, n->connect_timeout, err, cap);
    if (fd < 0) {
        return -1;
    }
    /* The connect phase uses the connect timeout; a response, especially the
     * toc stream, may take longer. */
    if (set_timeouts(fd, n->read_timeout) != 0) {
        snprintf(err, cap, "cannot set socket timeouts");
        close(fd);
        return -1;
    }

    full_len = strlen(n->u.path) + strlen(path) + 2;
    full = lr_xmalloc(full_len);
    if (strcmp(n->u.path, "/") == 0) {
        snprintf(full, full_len, "%s", path);
    } else {
        snprintf(full, full_len, "%s%s", n->u.path, path);
    }

    lr_buf_init(&req);
    lr_buf_addf(&req, "%s %s HTTP/1.1\r\n", method, full);
    if (n->u.port == 80) {
        lr_buf_addf(&req, "Host: %s\r\n", n->u.host);
    } else {
        lr_buf_addf(&req, "Host: %s:%d\r\n", n->u.host, n->u.port);
    }
    lr_buf_addf(&req, "User-Agent: %s/%s\r\n", LR_APP_NAME, LR_APP_VERSION);
    lr_buf_adds(&req, "Accept: application/json\r\n");
    lr_buf_adds(&req, "Accept-Charset: utf-8\r\n");
    lr_buf_adds(&req, "Connection: close\r\n");
    if (n->token[0]) {
        lr_buf_addf(&req, "Authorization: Bearer %s\r\n", n->token);
    }
    if (body) {
        lr_buf_addf(&req, "Content-Type: %s\r\n",
                    ctype ? ctype : "application/json");
        lr_buf_addf(&req, "Content-Length: %lu\r\n", (unsigned long)strlen(body));
    }
    lr_buf_adds(&req, "\r\n");
    if (body) {
        lr_buf_adds(&req, body);
    }

    if (write_all(fd, req.p, req.len) != 0) {
        snprintf(err, cap, "send failed: %s", strerror(errno));
        goto out;
    }

    lr_buf_init(&raw);
    for (;;) {
        char tmp[16384];
        ssize_t got = recv(fd, tmp, sizeof(tmp), 0);

        if (got > 0) {
            lr_buf_add(&raw, tmp, (size_t)got);
            if (raw.len > 8u * 1024u * 1024u) {
                snprintf(err, cap, "response too large");
                goto out_raw;
            }
        } else if (got == 0) {
            break; /* server closed: body must be complete now */
        } else if (errno == EINTR) {
            continue;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                snprintf(err, cap, "read timed out after %ds", n->read_timeout);
            } else {
                snprintf(err, cap, "read failed: %s", strerror(errno));
            }
            goto out_raw;
        }

        if (head_end < 0) {
            size_t at = 0;

            if (find_bytes(raw.p, raw.len, "\r\n\r\n", &at)) {
                head_end = (int)(at + 4);
            } else if (find_bytes(raw.p, raw.len, "\n\n", &at)) {
                head_end = (int)(at + 2);
            } else if (raw.len > 64 * 1024) {
                snprintf(err, cap, "response header too large");
                goto out_raw;
            }
            if (head_end >= 0) {
                char line[80];
                size_t take = (size_t)head_end < sizeof(line) - 1
                                  ? (size_t)head_end
                                  : sizeof(line) - 1;

                memcpy(line, raw.p, take);
                line[take] = '\0';
                if (sscanf(line, "HTTP/%*s %d", &status) != 1) {
                    snprintf(err, cap, "not an HTTP response");
                    goto out_raw;
                }
                content_length = header_long(raw.p, (size_t)head_end,
                                             "Content-Length", &clen_found);
                chunked = header_has(raw.p, (size_t)head_end,
                                     "Transfer-Encoding", "chunked");
                body_off = (size_t)head_end;
            }
        }

        if (head_end >= 0) {
            int ready;

            if (chunked) {
                ready = chunked_complete(raw.p, raw.len, body_off);
            } else if (status == 204 || status == 304) {
                ready = 1;
            } else if (clen_found && content_length >= 0) {
                ready = raw.len - body_off >= (size_t)content_length;
            } else {
                ready = 0; /* read until the server closes */
            }
            if (ready) {
                break;
            }
        }
    }

    if (head_end < 0) {
        snprintf(err, cap, "connection closed without a response");
        goto out_raw;
    }

    out->status = status;
    if (status == 204 || status == 304) {
        out->body = lr_xmalloc(1);
        out->body[0] = '\0';
        out->len = 0;
    } else if (chunked) {
        lr_buf dec;

        lr_buf_init(&dec);
        if (chunked_decode(raw.p, raw.len, body_off, &dec) != 0) {
            lr_buf_free(&dec);
            snprintf(err, cap, "malformed chunked body");
            goto out_raw;
        }
        out->len = dec.len;
        out->body = lr_buf_take(&dec); /* appends the NUL */
    } else {
        size_t want = raw.len - body_off;

        if (clen_found && content_length >= 0 &&
            (size_t)content_length < want) {
            want = (size_t)content_length;
        }
        out->body = lr_xmalloc(want + 1);
        memcpy(out->body, raw.p + body_off, want);
        out->body[want] = '\0';
        out->len = want;
    }
    /* One line per exchange: on the device this is the only way to tell a real
     * answer from a captive portal or a proxy page. Status and size come first
     * because `eips` clips the on-screen log at 42 columns. */
    lr_log("net: %d %luB %s %s", status, (unsigned long)out->len, method, full);
    rc = 0;

out_raw:
    lr_buf_free(&raw);
out:
    if (rc != 0) {
        lr_http_free(out);
    }
    lr_buf_free(&req);
    free(full);
    if (fd >= 0) {
        close(fd);
    }
    return rc;
}
