/*
 * tls.h — minimal blocking TLS client wrapper around mbedTLS.
 */
#ifndef LR_TLS_H
#define LR_TLS_H

#include <stddef.h>
#include <sys/types.h>

typedef struct lr_tls lr_tls;

/* Performs a TLS handshake over the already-connected socket `fd` for `host`.
 * Uses the embedded Mozilla CA bundle for verification unless `insecure` is
 * non-zero; `ca_file` (when non-empty) adds an extra PEM CA/self-signed cert.
 * Returns NULL and fills err on failure. */
lr_tls *lr_tls_open(int fd, const char *host, int insecure,
                    const char *ca_file, char *err, size_t cap);

int lr_tls_write(lr_tls *t, const char *p, size_t n);
/* Returns >0 bytes read, 0 on close/EOF, -1 on timeout or TLS error. */
ssize_t lr_tls_read(lr_tls *t, char *buf, size_t n);

int lr_tls_timed_out(const lr_tls *t);
const char *lr_tls_error(const lr_tls *t);
void lr_tls_close(lr_tls *t);

#endif /* LR_TLS_H */
