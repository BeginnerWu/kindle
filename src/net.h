/*
 * net.h — the little HTTP client the reader needs.
 *
 * Sockets, IPv4/IPv6 via getaddrinfo, HTTP/1.1 with content-length or
 * chunked bodies. HTTPS uses the bundled mbedTLS client with the embedded
 * Mozilla CA bundle; an optional PEM CA file adds private/self-signed roots,
 * and insecure_tls explicitly disables certificate checks.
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
    int insecure_tls;
    char tls_ca[256]; /* optional extra PEM CA / self-signed certificate */
    char proxy[256];   /* optional HTTP CONNECT proxy host:port */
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

/* Sets HTTPS certificate policy after lr_net_init(). ca_file may be empty. */
void lr_net_set_tls(lr_net *n, int insecure, const char *ca_file);

/* Sets an optional HTTP CONNECT proxy (host:port or http://host:port) after
 * lr_net_init(). Empty disables the proxy. TLS is still negotiated end to end
 * with the target server through the proxy tunnel. */
void lr_net_set_proxy(lr_net *n, const char *proxy);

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

/* Progress callback for lr_http_download(). `got` is the number of bytes now
 * on disk for this file (resume offset included); `total` is the full size
 * when known, or -1. Return non-zero to cancel the transfer (the bytes
 * received so far stay on disk so the next call can resume). */
typedef int (*lr_http_progress_fn)(void *ctx, long got, long total);

/* Streams `path` to dest_path without holding the body in memory. With
 * resume_from > 0 a Range request is sent: a 206 answer appends at
 * resume_from, while a 200 answer (server ignored Range) truncates and starts
 * over. *written receives the final size on disk, *total the expected full
 * size (or -1). Returns 0 on a complete transfer, 1 when cancelled by cb, -1
 * on error (err filled). Non-2xx answers are errors. */
int lr_http_download(lr_net *n, const char *path, long resume_from,
                     const char *dest_path, long *written, long *total,
                     lr_http_progress_fn cb, void *ctx, char *err, size_t cap);

#endif /* LR_NET_H */
