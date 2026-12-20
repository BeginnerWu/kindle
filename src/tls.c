#include "tls.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include "ca_bundle.h"
#include "ca_roots.h"
#include "lr.h"

struct lr_tls {
    int fd;
    int timed_out;
    char err[220];
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
    mbedtls_x509_crt ca;
};

static void tls_set_error(lr_tls *t, const char *what, int rc)
{
    char detail[128];

    if (!t) {
        return;
    }
    if (t->timed_out) {
        snprintf(t->err, sizeof(t->err), "%s timed out", what);
        return;
    }
    detail[0] = '\0';
    if (rc <= -0x0040 && rc >= -0x0052) {
        snprintf(t->err, sizeof(t->err), "%s failed: network error", what);
        return;
    }
    if (rc != 0) {
        mbedtls_strerror(rc, detail, sizeof(detail));
    }
    if (detail[0]) {
        snprintf(t->err, sizeof(t->err), "%s failed: %s", what, detail);
    } else {
        snprintf(t->err, sizeof(t->err), "%s failed", what);
    }
}

static int tls_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    lr_tls *t = (lr_tls *)ctx;
    size_t off = 0;

    while (off < len) {
        ssize_t n = send(t->fd, buf + off, len - off, 0);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                t->timed_out = 1;
                return MBEDTLS_ERR_SSL_WANT_WRITE;
            }
            return MBEDTLS_ERR_NET_SEND_FAILED;
        }
        if (n == 0) {
            return MBEDTLS_ERR_NET_SEND_FAILED;
        }
        off += (size_t)n;
    }
    return (int)len;
}

static int tls_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    lr_tls *t = (lr_tls *)ctx;

    for (;;) {
        ssize_t n = recv(t->fd, buf, len, 0);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                t->timed_out = 1;
                return MBEDTLS_ERR_SSL_WANT_READ;
            }
            return MBEDTLS_ERR_NET_RECV_FAILED;
        }
        return (int)n;
    }
}

static void tls_verify_error(lr_tls *t, uint32_t flags)
{
    char info[200];
    size_t i;
    size_t n;

    info[0] = '\0';
    mbedtls_x509_crt_verify_info(info, sizeof(info), "", flags);
    n = strlen(info);
    for (i = 0; i < n; i++) {
        if (info[i] == '\n' || info[i] == '\r') {
            info[i] = ' ';
        }
    }
    while (n > 0 && info[n - 1] == ' ') {
        info[--n] = '\0';
    }
    snprintf(t->err, sizeof(t->err), "TLS certificate verify failed: %s",
             info[0] ? info : "invalid certificate");
}

/* Verify the server chain against a custom CA (already parsed into t->ca)
 * and just the matching root from the embedded Mozilla bundle. */
static int tls_verify_peer(lr_tls *t, const char *host, int had_custom_ca)
{
    const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&t->ssl);
    const mbedtls_x509_crt *tail;
    unsigned char hash[32];
    uint32_t flags = 0;
    int found = 0;
    int i;
    int rc;

    if (!peer) {
        snprintf(t->err, sizeof(t->err), "TLS peer sent no certificate");
        return -1;
    }
    tail = peer;
    while (tail->next) {
        tail = tail->next;
    }
    if (tail->issuer_raw.p && tail->issuer_raw.len &&
        mbedtls_sha256_ret(tail->issuer_raw.p, tail->issuer_raw.len, hash,
                           0) == 0) {
        for (i = 0; i < LR_CA_ROOTS_COUNT; i++) {
            if (memcmp(hash, LR_CA_ROOTS[i].hash, sizeof(hash)) == 0) {
                unsigned int off = LR_CA_ROOTS[i].off;
                unsigned int len = LR_CA_ROOTS[i].len;
                char *pem = lr_xmalloc((size_t)len + 1);

                memcpy(pem, LR_CA_BUNDLE + off, len);
                pem[len] = '\0';
                rc = mbedtls_x509_crt_parse(
                    &t->ca, (const unsigned char *)pem, (size_t)len + 1);
                free(pem);
                if (rc == 0) {
                    found = 1;
                }
            }
        }
    }
    if (!found && !had_custom_ca) {
        /* Unusual chain encoding: fall back to the full bundle. With a custom
         * CA we already loaded the only roots that can help a private chain,
         * so avoid parsing all Mozilla roots on that path. */
        rc = mbedtls_x509_crt_parse(&t->ca,
                                    (const unsigned char *)LR_CA_BUNDLE,
                                    sizeof(LR_CA_BUNDLE));
        if (rc < 0) {
            tls_set_error(t, "CA bundle parse", rc);
            return -1;
        }
    }
    rc = mbedtls_x509_crt_verify((mbedtls_x509_crt *)peer, &t->ca, NULL, host,
                                 &flags, NULL, NULL);
    if (rc != 0 || flags != 0) {
        if (flags != 0) {
            tls_verify_error(t, flags);
        } else {
            tls_set_error(t, "TLS certificate verify", rc);
        }
        return -1;
    }
    return 0;
}

static void tls_free(lr_tls *t)
{
    if (!t) {
        return;
    }
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    mbedtls_x509_crt_free(&t->ca);
    mbedtls_ctr_drbg_free(&t->drbg);
    mbedtls_entropy_free(&t->entropy);
    free(t);
}

lr_tls *lr_tls_open(int fd, const char *host, int insecure,
                    const char *ca_file, char *err, size_t cap)
{
    static const unsigned char pers[] = "lightreader-tls";
    lr_tls *t;
    int rc;

    if (err && cap) {
        err[0] = '\0';
    }
    if (!host || !host[0]) {
        if (err && cap) {
            snprintf(err, cap, "TLS requires a host name");
        }
        return NULL;
    }
    t = lr_xmalloc(sizeof(*t));
    memset(t, 0, sizeof(*t));
    t->fd = fd;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_ctr_drbg_init(&t->drbg);
    mbedtls_entropy_init(&t->entropy);
    mbedtls_x509_crt_init(&t->ca);

    rc = mbedtls_ctr_drbg_seed(&t->drbg, mbedtls_entropy_func, &t->entropy,
                               pers, sizeof(pers) - 1);
    if (rc != 0) {
        tls_set_error(t, "random init", rc);
        goto fail;
    }
    rc = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        tls_set_error(t, "TLS config", rc);
        goto fail;
    }
    /* The chain is verified right after the handshake against either the
     * matching root from the embedded bundle or a custom CA file; keeping
     * the handshake itself in VERIFY_NONE mode lets us avoid parsing all
     * Mozilla roots on every connection. */
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_NONE);
    if (!insecure && ca_file && ca_file[0]) {
        rc = mbedtls_x509_crt_parse_file(&t->ca, ca_file);
        if (rc < 0) {
            snprintf(t->err, sizeof(t->err), "cannot load CA file %s",
                     ca_file);
            goto fail;
        }
    }
    if (insecure) {
        lr_log("tls: certificate verification disabled");
    }
    mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
    rc = mbedtls_ssl_setup(&t->ssl, &t->conf);
    if (rc != 0) {
        tls_set_error(t, "TLS setup", rc);
        goto fail;
    }
    rc = mbedtls_ssl_set_hostname(&t->ssl, host);
    if (rc != 0) {
        tls_set_error(t, "TLS host name", rc);
        goto fail;
    }
    mbedtls_ssl_set_bio(&t->ssl, t, tls_bio_send, tls_bio_recv, NULL);

    for (;;) {
        t->timed_out = 0;
        rc = mbedtls_ssl_handshake(&t->ssl);
        if (rc == 0) {
            break;
        }
        if ((rc == MBEDTLS_ERR_SSL_WANT_READ ||
             rc == MBEDTLS_ERR_SSL_WANT_WRITE) &&
            !t->timed_out) {
            continue;
        }
        tls_set_error(t, "TLS handshake", rc);
        goto fail;
    }
    if (!insecure && tls_verify_peer(t, host, ca_file && ca_file[0]) != 0) {
        goto fail;
    }
    lr_log("tls: %s %s %s", host, mbedtls_ssl_get_version(&t->ssl),
           mbedtls_ssl_get_ciphersuite(&t->ssl));
    return t;

fail:
    if (err && cap) {
        snprintf(err, cap, "%s", t->err[0] ? t->err : "TLS handshake failed");
    }
    tls_free(t);
    return NULL;
}

int lr_tls_write(lr_tls *t, const char *p, size_t n)
{
    size_t off = 0;

    if (!t) {
        return -1;
    }
    while (off < n) {
        int rc;

        t->timed_out = 0;
        rc = mbedtls_ssl_write(&t->ssl, (const unsigned char *)p + off,
                               n - off);
        if (rc > 0) {
            off += (size_t)rc;
            continue;
        }
        if (rc == 0) {
            tls_set_error(t, "TLS write", 0);
            return -1;
        }
        if ((rc == MBEDTLS_ERR_SSL_WANT_READ ||
             rc == MBEDTLS_ERR_SSL_WANT_WRITE) &&
            !t->timed_out) {
            continue;
        }
        tls_set_error(t, "TLS write", rc);
        return -1;
    }
    return 0;
}

ssize_t lr_tls_read(lr_tls *t, char *buf, size_t n)
{
    if (!t) {
        return -1;
    }
    for (;;) {
        int rc;

        t->timed_out = 0;
        rc = mbedtls_ssl_read(&t->ssl, (unsigned char *)buf, n);
        if (rc > 0) {
            return (ssize_t)rc;
        }
        if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ||
            rc == MBEDTLS_ERR_SSL_CONN_EOF) {
            return 0;
        }
        if ((rc == MBEDTLS_ERR_SSL_WANT_READ ||
             rc == MBEDTLS_ERR_SSL_WANT_WRITE) &&
            !t->timed_out) {
            continue;
        }
        tls_set_error(t, "TLS read", rc);
        return -1;
    }
}

int lr_tls_timed_out(const lr_tls *t)
{
    return t ? t->timed_out : 0;
}

const char *lr_tls_error(const lr_tls *t)
{
    if (!t) {
        return "TLS error";
    }
    return t->err[0] ? t->err : "TLS error";
}

void lr_tls_close(lr_tls *t)
{
    tls_free(t);
}
