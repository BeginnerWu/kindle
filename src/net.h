/*
 * net.h — the little HTTP client the reader needs.
 *
 * Plain sockets, IPv4/IPv6 via getaddrinfo, HTTP/1.1 with content-length or
 * chunked bodies. HTTPS is rejected with a clear message instead of failing
 * mysteriously: TLS is not linked in (the binary depends on libc only).
 */

#ifndef LR_NET_H
#define LR_NET_H

#include "lr.h"

typedef struct {
    int tls;
    char host[128];
    int port;
    char path[1024]; /* always starts with '/' */
} lr_url;

typedef struct {
    lr_url u;           /* scheme/host/port and the path prefix */
    char base[300];     /* scheme://host:port, for logs */
    char token[256];
    int connect_timeout; /* seconds */
    int read_timeout;
} lr_net;

typedef struct {
    int status; /* HTTP status code; 0 when no response was parsed */
    char *body; /* NUL-terminated for convenience, not for binary data */
    size_t len;
} lr_http;

/* Accepts "host:port", "http://host:port", "http://host:port/prefix" and
 * "https://...". A missing scheme means http, which is what a LAN Kindle
 * deployment uses. */
int lr_url_parse(const char *s, lr_url *u);

/* Fills base from a server string (scheme added when missing). Token may be
 * empty. Returns 0, or -1 when the server is unusable. */
int lr_net_init(lr_net *n, const char *server, const char *token,
                int connect_timeout, int read_timeout);

void lr_http_free(lr_http *r);

/* Percent-encodes s for use in a path segment or query value. Everything
 * outside the unreserved set is escaped, which is also correct for hrefs that
 * contain spaces or CJK. */
void lr_url_encode(lr_buf *out, const char *s);

/* path is appended to n->base verbatim, so callers pass "/api/...".
 * body may be NULL; ctype is ignored then. Returns 0 when a response arrived
 * (any status >= 100), -1 on transport/parse errors with a reason in err. */
int lr_http_do(lr_net *n, const char *method, const char *path,
               const char *body, const char *ctype,
               lr_http *out, char *err, size_t errcap);

#endif /* LR_NET_H */
