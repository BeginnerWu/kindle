#include "net.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "tls.h"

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

void lr_net_set_tls(lr_net *n, int insecure, const char *ca_file)
{
    if (!n) {
        return;
    }
    n->insecure_tls = insecure ? 1 : 0;
    if (ca_file && ca_file[0]) {
        snprintf(n->tls_ca, sizeof(n->tls_ca), "%s", ca_file);
    } else {
        n->tls_ca[0] = '\0';
    }
}

void lr_net_set_proxy(lr_net *n, const char *proxy)
{
    if (!n) {
        return;
    }
    if (proxy && proxy[0]) {
        snprintf(n->proxy, sizeof(n->proxy), "%s", proxy);
    } else {
        n->proxy[0] = '\0';
    }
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

static int connect_host(const char *host, int port_int, int timeout_s,
                        int is_proxy, char *err, size_t cap)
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
    snprintf(port, sizeof(port), "%d", port_int);

    rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        snprintf(err, cap, is_proxy ? "cannot resolve proxy %s: %s"
                                    : "cannot resolve %s: %s",
                 host, rc == EAI_SYSTEM ? strerror(errno) : "lookup failed");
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
        lr_log("net: connected to %s%s:%s", is_proxy ? "proxy " : "",
               host, port);
        break;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        snprintf(err, cap, is_proxy ? "cannot connect to proxy %s:%d"
                                    : "cannot connect to %s:%d",
                 host, port_int);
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

static int parse_proxy(const char *s, char *host, size_t hcap, int *port)
{
    lr_url u;

    if (!s || !s[0] || lr_url_parse(s, &u) != 0 || u.tls) {
        return -1;
    }
    if (u.path[0] != '/' || u.path[1] != '\0' || u.port <= 0 ||
        u.port > 65535) {
        return -1;
    }
    if (strlen(u.host) >= hcap) {
        return -1;
    }
    strcpy(host, u.host);
    *port = u.port;
    return 0;
}

/* Establishes an HTTP CONNECT tunnel to host:port over an already-connected
 * proxy socket. Reads the reply a byte at a time so no TLS bytes can be
 * consumed accidentally. */
static int proxy_tunnel(int fd, const char *host, int port, char *err,
                        size_t cap)
{
    char authority[192];
    char req[256];
    char buf[1024];
    size_t n = 0;
    int rn;
    int status = 0;
    ssize_t r;

    if (strchr(host, ':')) {
        snprintf(authority, sizeof(authority), "[%s]", host);
    } else {
        snprintf(authority, sizeof(authority), "%s", host);
    }
    rn = snprintf(req, sizeof(req),
                  "CONNECT %s:%d HTTP/1.1\r\nHost: %s:%d\r\n\r\n",
                  authority, port, authority, port);
    if (rn <= 0 || (size_t)rn >= sizeof(req)) {
        snprintf(err, cap, "proxy request too long");
        return -1;
    }
    if (write_all(fd, req, (size_t)rn) != 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            snprintf(err, cap, "proxy CONNECT timed out");
        } else {
            snprintf(err, cap, "proxy write failed: %s", strerror(errno));
        }
        return -1;
    }
    while (n + 1 < sizeof(buf)) {
        r = recv(fd, buf + n, 1, 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                snprintf(err, cap, "proxy CONNECT timed out");
            } else {
                snprintf(err, cap, "proxy read failed: %s",
                         strerror(errno));
            }
            return -1;
        }
        if (r == 0) {
            snprintf(err, cap, "proxy closed before CONNECT reply");
            return -1;
        }
        n++;
        buf[n] = '\0';
        if (n >= 4 && memcmp(buf + n - 4, "\r\n\r\n", 4) == 0) {
            break;
        }
    }
    if (n < 4 || strstr(buf, "\r\n\r\n") == NULL) {
        snprintf(err, cap, "proxy CONNECT reply too large");
        return -1;
    }
    if (sscanf(buf, "HTTP/%*s %d", &status) != 1) {
        snprintf(err, cap, "invalid proxy CONNECT reply");
        return -1;
    }
    if (status < 200 || status >= 300) {
        snprintf(err, cap, "proxy CONNECT failed: HTTP %d", status);
        return -1;
    }
    return 0;
}

typedef struct {
    int fd;
    lr_tls *tls;
    int timed_out;
    char err[220];
} lr_conn;

static int conn_open(lr_conn *c, const lr_net *n, char *err, size_t cap)
{
    int fd;

    memset(c, 0, sizeof(*c));
    c->fd = -1;
    if (n->proxy[0]) {
        char phost[128];
        int pport = 0;

        if (parse_proxy(n->proxy, phost, sizeof(phost), &pport) != 0) {
            snprintf(err, cap, "invalid proxy %s", n->proxy);
            return -1;
        }
        fd = connect_host(phost, pport, n->connect_timeout, 1, err, cap);
        if (fd < 0) {
            return -1;
        }
        if (proxy_tunnel(fd, n->u.host, n->u.port, err, cap) != 0) {
            close(fd);
            return -1;
        }
    } else {
        fd = connect_host(n->u.host, n->u.port, n->connect_timeout, 0, err,
                          cap);
        if (fd < 0) {
            return -1;
        }
    }
    c->fd = fd;
    if (n->u.tls) {
        c->tls = lr_tls_open(fd, n->u.host, n->insecure_tls, n->tls_ca, err,
                             cap);
        if (!c->tls) {
            close(fd);
            c->fd = -1;
            return -1;
        }
    }
    if (set_timeouts(fd, n->read_timeout) != 0) {
        snprintf(err, cap, "cannot set socket timeouts");
        if (c->tls) {
            lr_tls_close(c->tls);
            c->tls = NULL;
        }
        close(fd);
        c->fd = -1;
        return -1;
    }
    return 0;
}

static void conn_close(lr_conn *c)
{
    if (!c) {
        return;
    }
    if (c->tls) {
        lr_tls_close(c->tls);
        c->tls = NULL;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
}

static int conn_write(lr_conn *c, const char *p, size_t n)
{
    if (!c->tls) {
        return write_all(c->fd, p, n);
    }
    if (lr_tls_write(c->tls, p, n) != 0) {
        c->timed_out = lr_tls_timed_out(c->tls);
        snprintf(c->err, sizeof(c->err), "%s", lr_tls_error(c->tls));
        errno = c->timed_out ? EAGAIN : EIO;
        return -1;
    }
    return 0;
}

static ssize_t conn_read(lr_conn *c, char *buf, size_t n)
{
    ssize_t r;

    if (!c->tls) {
        return recv(c->fd, buf, n, 0);
    }
    r = lr_tls_read(c->tls, buf, n);
    if (r < 0) {
        c->timed_out = lr_tls_timed_out(c->tls);
        snprintf(c->err, sizeof(c->err), "%s", lr_tls_error(c->tls));
        errno = c->timed_out ? EAGAIN : EIO;
    }
    return r;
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
    lr_conn conn;
    int rc = -1;
    int head_end = -1;
    long content_length = -1;
    int chunked = 0;
    int clen_found = 0;
    int status = 0;
    size_t body_off = 0;

    memset(out, 0, sizeof(*out));
    memset(&conn, 0, sizeof(conn));
    conn.fd = -1;
    if (!n || !method || !path) {
        snprintf(err, cap, "bad request");
        return -1;
    }
    if (conn_open(&conn, n, err, cap) != 0) {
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
    if (n->u.port == (n->u.tls ? 443 : 80)) {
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

    if (conn_write(&conn, req.p, req.len) != 0) {
        snprintf(err, cap, "send failed: %s",
                 conn.err[0] ? conn.err : strerror(errno));
        goto out;
    }

    lr_buf_init(&raw);
    for (;;) {
        char tmp[16384];
        ssize_t got = conn_read(&conn, tmp, sizeof(tmp));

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
                snprintf(err, cap, "read failed: %s",
                         conn.err[0] ? conn.err : strerror(errno));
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
    conn_close(&conn);
    return rc;
}

/* ---- streaming download (Range resume) ---------------------------------- */

typedef struct {
    FILE *f;
    long got;
    long total;
    lr_http_progress_fn cb;
    void *ctx;
} dl_sink;

typedef struct {
    int state; /* 0 size line, 1 data, 2 data CRLF, 3 trailers, 4 done */
    long rem;
    int digits;
    int ext; /* inside a ;chunk-extension, skip to end of line */
    char line[64];
    int linelen;
    char tail[4];
    int taillen;
} dl_chunk_state;

/* Returns 0 ok, 1 cancelled by callback, -1 write error. */
static int dl_sink_write(dl_sink *s, const char *p, size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (fwrite(p, 1, n, s->f) != n) {
        return -1;
    }
    s->got += (long)n;
    if (s->cb && s->cb(s->ctx, s->got, s->total) != 0) {
        return 1;
    }
    return 0;
}

/* Incremental chunked transfer decoding. Returns 0 ok, 1 cancelled, -1 bad
 * framing or write error. */
static int dl_chunk_feed(dl_chunk_state *cs, dl_sink *s, const char *p, size_t n)
{
    size_t i = 0;

    while (i < n && cs->state != 4) {
        if (cs->state == 0) {
            char c = p[i++];

            if (c == '\n') {
                long parsed = cs->rem;

                if (!cs->digits) {
                    return -1;
                }
                cs->state = parsed == 0 ? 3 : 1;
                cs->rem = parsed;
                cs->taillen = 0;
                cs->digits = 0;
                cs->ext = 0;
                cs->linelen = 0;
            } else if (c == '\r') {
                continue;
            } else if (cs->ext) {
                continue;
            } else if (c == ';') {
                cs->ext = 1;
            } else if (c == ' ' || c == '\t') {
                continue;
            } else if (cs->linelen >= (int)sizeof(cs->line) - 1) {
                return -1;
            } else {
                int v;

                cs->line[cs->linelen++] = c;
                if (c >= '0' && c <= '9') {
                    v = c - '0';
                } else if (c >= 'a' && c <= 'f') {
                    v = c - 'a' + 10;
                } else if (c >= 'A' && c <= 'F') {
                    v = c - 'A' + 10;
                } else {
                    return -1;
                }
                cs->rem = cs->rem * 16 + v;
                cs->digits = 1;
            }
        } else if (cs->state == 1) {
            size_t take = n - i;

            if ((long)take > cs->rem) {
                take = (size_t)cs->rem;
            }
            {
                int wr = dl_sink_write(s, p + i, take);

                if (wr != 0) {
                    return wr;
                }
            }
            i += take;
            cs->rem -= (long)take;
            if (cs->rem == 0) {
                cs->state = 2;
            }
        } else if (cs->state == 2) {
            char c = p[i++];

            if (c == '\r') {
                continue;
            }
            if (c != '\n') {
                return -1;
            }
            cs->state = 0;
            cs->rem = 0;
            cs->digits = 0;
            cs->linelen = 0;
        } else if (cs->state == 3) {
            char c = p[i++];

            if (cs->taillen < 4) {
                cs->tail[cs->taillen++] = c;
            } else {
                memmove(cs->tail, cs->tail + 1, 3);
                cs->tail[3] = c;
            }
            if (cs->taillen == 2 && cs->tail[0] == '\r' && cs->tail[1] == '\n') {
                cs->state = 4;
            } else if (cs->taillen == 4 && cs->tail[0] == '\r' &&
                       cs->tail[1] == '\n' && cs->tail[2] == '\r' &&
                       cs->tail[3] == '\n') {
                cs->state = 4;
            }
        }
    }
    return 0;
}

/* Copies a header value into out without the trailing CR/LF. */
static void header_text(const char *raw, size_t head_end, const char *name,
                        char *out, size_t cap)
{
    const char *v = header_value(raw, head_end, name);
    size_t n = 0;

    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!v) {
        return;
    }
    while (v + n < raw + head_end && v[n] != '\r' && v[n] != '\n' &&
           n + 1 < cap) {
        out[n] = v[n];
        n++;
    }
    out[n] = '\0';
}

/* Parses "bytes START-END/TOTAL" (TOTAL may be "*"). Returns 0 when the
 * value looks like a content range; TOTAL is -1 when unknown. */
static int parse_content_range(const char *s, long *start, long *end,
                               long *total)
{
    const char *p;
    char *endp;
    long a;
    long b;
    long t = -1;

    if (!s || strncmp(s, "bytes ", 6) != 0) {
        return -1;
    }
    p = s + 6;
    while (*p == ' ') {
        p++;
    }
    a = strtol(p, &endp, 10);
    if (endp == p || *endp != '-') {
        return -1;
    }
    p = endp + 1;
    b = strtol(p, &endp, 10);
    if (endp == p || *endp != '/') {
        return -1;
    }
    p = endp + 1;
    if (*p != '*') {
        t = strtol(p, &endp, 10);
        if (endp == p) {
            return -1;
        }
    }
    if (start) {
        *start = a;
    }
    if (end) {
        *end = b;
    }
    if (total) {
        *total = t;
    }
    return 0;
}

int lr_http_download(lr_net *n, const char *path, long resume_from,
                     const char *dest_path, long *written, long *total,
                     lr_http_progress_fn cb, void *ctx, char *err, size_t cap)
{
    lr_buf req;
    lr_buf raw;
    char *full = NULL;
    size_t full_len;
    lr_conn conn;
    int rc = -1;
    int head_end = -1;
    int status = 0;
    int chunked = 0;
    int clen_found = 0;
    long content_length = -1;
    long range_start = -1;
    long range_end = -1;
    long range_total = -1;
    long start_from = 0;
    long expected_body = -1;
    long full_total = -1;
    long body_seen = 0;
    int file_open = 0;
    dl_sink sink;
    dl_chunk_state cstate;
    char cr[160];

    if (written) {
        *written = 0;
    }
    if (total) {
        *total = -1;
    }
    memset(&sink, 0, sizeof(sink));
    memset(&cstate, 0, sizeof(cstate));
    memset(&conn, 0, sizeof(conn));
    conn.fd = -1;
    if (!n || !path || !dest_path) {
        snprintf(err, cap, "bad request");
        return -1;
    }
    if (resume_from < 0) {
        resume_from = 0;
    }
    if (conn_open(&conn, n, err, cap) != 0) {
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
    lr_buf_addf(&req, "GET %s HTTP/1.1\r\n", full);
    if (n->u.port == (n->u.tls ? 443 : 80)) {
        lr_buf_addf(&req, "Host: %s\r\n", n->u.host);
    } else {
        lr_buf_addf(&req, "Host: %s:%d\r\n", n->u.host, n->u.port);
    }
    lr_buf_addf(&req, "User-Agent: %s/%s\r\n", LR_APP_NAME, LR_APP_VERSION);
    lr_buf_adds(&req, "Accept: application/pdf, application/octet-stream, "
                      "*/*\r\n");
    lr_buf_adds(&req, "Connection: close\r\n");
    if (n->token[0]) {
        lr_buf_addf(&req, "Authorization: Bearer %s\r\n", n->token);
    }
    if (resume_from > 0) {
        lr_buf_addf(&req, "Range: bytes=%ld-\r\n", resume_from);
    }
    lr_buf_adds(&req, "\r\n");

    if (conn_write(&conn, req.p, req.len) != 0) {
        snprintf(err, cap, "send failed: %s",
                 conn.err[0] ? conn.err : strerror(errno));
        goto out;
    }

    /* Read until the response head is complete. A little body may arrive in
     * the same read and is kept in raw for the streaming phase below. */
    lr_buf_init(&raw);
    for (;;) {
        char tmp[16384];
        ssize_t got;
        size_t at = 0;

        if (head_end < 0) {
            if (find_bytes(raw.p, raw.len, "\r\n\r\n", &at)) {
                head_end = (int)(at + 4);
            } else if (find_bytes(raw.p, raw.len, "\n\n", &at)) {
                head_end = (int)(at + 2);
            } else if (raw.len > 64 * 1024) {
                snprintf(err, cap, "response header too large");
                goto out_raw;
            }
        }
        if (head_end >= 0) {
            break;
        }
        got = conn_read(&conn, tmp, sizeof(tmp));
        if (got > 0) {
            lr_buf_add(&raw, tmp, (size_t)got);
        } else if (got == 0) {
            snprintf(err, cap, "connection closed without a response");
            goto out_raw;
        } else if (errno == EINTR) {
            continue;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                snprintf(err, cap, "read timed out after %ds", n->read_timeout);
            } else {
                snprintf(err, cap, "read failed: %s",
                         conn.err[0] ? conn.err : strerror(errno));
            }
            goto out_raw;
        }
    }

    {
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
    }
    content_length = header_long(raw.p, (size_t)head_end, "Content-Length",
                                 &clen_found);
    chunked = header_has(raw.p, (size_t)head_end, "Transfer-Encoding",
                         "chunked");
    header_text(raw.p, (size_t)head_end, "Content-Range", cr, sizeof(cr));

    if (status != 200 && status != 206) {
        snprintf(err, cap, "下载失败 (HTTP %d)", status);
        lr_log("net: download HTTP %d %s", status, full);
        goto out_raw;
    }
    if (status == 206) {
        if (parse_content_range(cr, &range_start, &range_end,
                                &range_total) == 0) {
            start_from = range_start;
            if (resume_from > 0 && range_start != resume_from) {
                snprintf(err, cap, "server returned a different range");
                goto out_raw;
            }
            if (range_end >= range_start) {
                expected_body = range_end - range_start + 1;
            }
        } else {
            start_from = resume_from;
        }
        full_total = range_total;
    } else {
        start_from = 0; /* full body, even if Range was ignored */
    }
    if (!chunked) {
        if (expected_body < 0 && clen_found && content_length >= 0) {
            expected_body = content_length;
        }
        if (full_total < 0 && expected_body >= 0) {
            full_total = start_from + expected_body;
        }
    } else if (full_total < 0 && status == 200 && !chunked) {
        full_total = -1;
    }

    sink.f = fopen(dest_path, start_from > 0 ? "ab" : "wb");
    if (!sink.f) {
        snprintf(err, cap, "cannot write %s: %s", dest_path, strerror(errno));
        goto out_raw;
    }
    file_open = 1;
    sink.got = start_from;
    sink.total = full_total;
    sink.cb = cb;
    sink.ctx = ctx;

    {
        size_t body_off = (size_t)head_end;
        const char *p = raw.p + body_off;
        size_t nleft = raw.len - body_off;
        int stop = 0;

        while (!stop) {
            if (nleft > 0) {
                int wr;

                if (chunked) {
                    wr = dl_chunk_feed(&cstate, &sink, p, nleft);
                    body_seen += (long)nleft;
                    if (cstate.state == 4) {
                        stop = 1;
                    }
                } else {
                    size_t use = nleft;

                    if (expected_body >= 0 &&
                        (long)use > expected_body - body_seen) {
                        use = (size_t)(expected_body - body_seen);
                    }
                    wr = dl_sink_write(&sink, p, use);
                    body_seen += (long)use;
                    if (expected_body >= 0 && body_seen >= expected_body) {
                        stop = 1;
                    }
                }
                if (wr < 0) {
                    snprintf(err, cap, "write failed: %s", strerror(errno));
                    goto out_raw;
                }
                if (wr > 0) {
                    rc = 1;
                    goto out_raw;
                }
            }
            if (stop) {
                break;
            }
            {
                char tmp[16384];
                ssize_t got = conn_read(&conn, tmp, sizeof(tmp));

                if (got > 0) {
                    p = tmp;
                    nleft = (size_t)got;
                } else if (got == 0) {
                    if (chunked && cstate.state != 4) {
                        snprintf(err, cap, "connection closed mid-download");
                        goto out_raw;
                    }
                    if (!chunked && expected_body >= 0 &&
                        body_seen < expected_body) {
                        snprintf(err, cap, "download truncated (%ld of %ld)",
                                 (long)(sink.got), full_total);
                        goto out_raw;
                    }
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        snprintf(err, cap, "read timed out after %ds",
                                 n->read_timeout);
                    } else {
                        snprintf(err, cap, "read failed: %s",
                                 conn.err[0] ? conn.err : strerror(errno));
                    }
                    goto out_raw;
                }
            }
        }
    }

    if (fflush(sink.f) != 0) {
        snprintf(err, cap, "write failed: %s", strerror(errno));
        goto out_raw;
    }
    if (written) {
        *written = sink.got;
    }
    if (total) {
        *total = full_total;
    }
    lr_log("net: download %ldB/%ldB %s", sink.got, full_total, full);
    rc = 0;

out_raw:
    if (file_open) {
        fclose(sink.f);
        if (rc != 0 && written) {
            *written = sink.got;
        }
        if (rc != 0 && total) {
            *total = full_total;
        }
    }
    lr_buf_free(&raw);
out:
    lr_buf_free(&req);
    free(full);
    conn_close(&conn);
    return rc;
}
