/*
 * EagleOS v0.20.0 — Shared TLS 1.2 / 1.3 Client Transport (mbedTLS 3.6.x LTS)
 * Used by both /bin/fetch and /bin/pkg for HTTPS downloads over AF_INET TCP.
 * Compiles cleanly both with -DEAGLEOS_HAVE_MBEDTLS and in HTTP-only fallback mode.
 */
#ifndef EAGLEOS_TLS_CLIENT_H
#define EAGLEOS_TLS_CLIENT_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef EAGLEOS_HAVE_MBEDTLS
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#endif

#define EAGLEOS_DEFAULT_CA_PATH "/etc/ssl/certs/ca-certificates.crt"

struct eagle_tls_conn {
    int  fd;
    bool use_tls;
#ifdef EAGLEOS_HAVE_MBEDTLS
    bool tls_active;
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_x509_crt         cacert;
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context drbg;
#endif
};

static inline void eagle_tls_init(struct eagle_tls_conn *c, int fd)
{
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->use_tls = false;
}

#ifdef EAGLEOS_HAVE_MBEDTLS

static int eagle_tls_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    int fd = *(const int *)ctx;
    ssize_t n = send(fd, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return (int)n;
}

static int eagle_tls_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    int fd = *(const int *)ctx;
    ssize_t n = recv(fd, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    if (n == 0) {
        return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    }
    return (int)n;
}

static inline bool eagle_tls_available(void) { return true; }

static inline bool eagle_tls_handshake(struct eagle_tls_conn *c, const char *hostname,
                                       const char *ca_path, bool insecure, bool verbose,
                                       const char *prog)
{
    static bool psa_ready = false;
    if (!psa_ready) {
        psa_status_t pst = psa_crypto_init();
        if (pst != PSA_SUCCESS) {
            fprintf(stderr, "%s: psa_crypto_init failed (%d)\n", prog, (int)pst);
            return false;
        }
        psa_ready = true;
    }

    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_x509_crt_init(&c->cacert);
    mbedtls_entropy_init(&c->entropy);
    mbedtls_ctr_drbg_init(&c->drbg);
    c->tls_active = true;

    const char *pers = "eagleos-tls-v0200";
    int ret = mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->entropy,
                                    (const unsigned char *)pers, strlen(pers));
    if (ret != 0) {
        char ebuf[128];
        mbedtls_strerror(ret, ebuf, sizeof(ebuf));
        fprintf(stderr, "%s: TLS PRNG seed failed: %s (-0x%04x)\n", prog, ebuf, (unsigned)(-ret));
        return false;
    }

    ret = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        fprintf(stderr, "%s: TLS config defaults failed (-0x%04x)\n", prog, (unsigned)(-ret));
        return false;
    }

    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);

    if (insecure) {
        mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE);
    } else {
        const char *candidates[4] = {
            ca_path,
            EAGLEOS_DEFAULT_CA_PATH,
            "/mnt/etc/ssl/certs/ca-certificates.crt",
            "/etc/pki/tls/certs/ca-bundle.crt"
        };
        const char *loaded_ca = NULL;
        for (size_t i = 0U; i < 4U; i++) {
            if (candidates[i] == NULL || candidates[i][0] == '\0') { continue; }
            if (access(candidates[i], R_OK) != 0) { continue; }
            int pr = mbedtls_x509_crt_parse_file(&c->cacert, candidates[i]);
            if (pr >= 0) {
                loaded_ca = candidates[i];
                break;
            }
        }
        if (loaded_ca == NULL) {
            fprintf(stderr, "%s: CA bundle not found at %s (pass -k/--insecure or --cacert)\n",
                    prog, ca_path ? ca_path : EAGLEOS_DEFAULT_CA_PATH);
            return false;
        }
        if (verbose) {
            fprintf(stderr, "%s: loaded CA trust store %s\n", prog, loaded_ca);
        }
        mbedtls_ssl_conf_ca_chain(&c->conf, &c->cacert, NULL);
        mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    }

    ret = mbedtls_ssl_setup(&c->ssl, &c->conf);
    if (ret != 0) {
        fprintf(stderr, "%s: TLS setup failed (-0x%04x)\n", prog, (unsigned)(-ret));
        return false;
    }

    if (hostname != NULL && hostname[0] != '\0') {
        ret = mbedtls_ssl_set_hostname(&c->ssl, hostname);
        if (ret != 0) {
            fprintf(stderr, "%s: TLS SNI hostname failed (-0x%04x)\n", prog, (unsigned)(-ret));
            return false;
        }
    }

    mbedtls_ssl_set_bio(&c->ssl, &c->fd, eagle_tls_bio_send, eagle_tls_bio_recv, NULL);

    while ((ret = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            char ebuf[128];
            mbedtls_strerror(ret, ebuf, sizeof(ebuf));
            fprintf(stderr, "%s: TLS handshake failed: %s (-0x%04x)\n", prog, ebuf, (unsigned)(-ret));
            uint32_t vflags = mbedtls_ssl_get_verify_result(&c->ssl);
            if (vflags != 0U && vflags != 0xFFFFFFFFU) {
                char vbuf[256];
                mbedtls_x509_crt_verify_info(vbuf, sizeof(vbuf), "  ! ", vflags);
                fprintf(stderr, "%s: certificate verification details:\n%s", prog, vbuf);
                fprintf(stderr, "%s: hint: sync wall-clock with 'ntpdate' if clock is skewed.\n", prog);
            }
            return false;
        }
    }

    c->use_tls = true;
    if (verbose) {
        fprintf(stderr, "%s: TLS connected (%s, cipher=%s)\n",
                prog, mbedtls_ssl_get_version(&c->ssl), mbedtls_ssl_get_ciphersuite(&c->ssl));
    }
    return true;
}

static inline bool eagle_tls_send_all(struct eagle_tls_conn *c, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0U;
    while (sent < len) {
        if (c->use_tls) {
            int n = mbedtls_ssl_write(&c->ssl, p + sent, len - sent);
            if (n > 0) { sent += (size_t)n; continue; }
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) { continue; }
            return false;
        } else {
            ssize_t n = send(c->fd, p + sent, len - sent, 0);
            if (n <= 0) { return false; }
            sent += (size_t)n;
        }
    }
    return true;
}

static inline ssize_t eagle_tls_recv(struct eagle_tls_conn *c, void *buf, size_t len)
{
    if (!c->use_tls) {
        return recv(c->fd, buf, len, 0);
    }
    for (;;) {
        int n = mbedtls_ssl_read(&c->ssl, (unsigned char *)buf, len);
        if (n > 0) { return (ssize_t)n; }
        if (n == 0 || n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { return 0; }
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) { continue; }
        return -1;
    }
}

static inline void eagle_tls_close(struct eagle_tls_conn *c)
{
    if (c->tls_active) {
        if (c->use_tls) {
            (void)mbedtls_ssl_close_notify(&c->ssl);
        }
        mbedtls_x509_crt_free(&c->cacert);
        mbedtls_ssl_free(&c->ssl);
        mbedtls_ssl_config_free(&c->conf);
        mbedtls_ctr_drbg_free(&c->drbg);
        mbedtls_entropy_free(&c->entropy);
        c->tls_active = false;
        c->use_tls = false;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
}

#else /* HTTP-only fallback when mbedTLS port has not been built yet */

static inline bool eagle_tls_available(void) { return false; }

static inline bool eagle_tls_handshake(struct eagle_tls_conn *c, const char *hostname,
                                       const char *ca_path, bool insecure, bool verbose,
                                       const char *prog)
{
    (void)c; (void)hostname; (void)ca_path; (void)insecure; (void)verbose;
    fprintf(stderr, "%s: HTTPS/TLS requires the mbedTLS port — run './ports/mbedtls.sh' on the host and rebuild.\n",
            prog);
    return false;
}

static inline bool eagle_tls_send_all(struct eagle_tls_conn *c, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0U;
    while (sent < len) {
        ssize_t n = send(c->fd, p + sent, len - sent, 0);
        if (n <= 0) { return false; }
        sent += (size_t)n;
    }
    return true;
}

static inline ssize_t eagle_tls_recv(struct eagle_tls_conn *c, void *buf, size_t len)
{
    return recv(c->fd, buf, len, 0);
}

static inline void eagle_tls_close(struct eagle_tls_conn *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
}

#endif /* EAGLEOS_HAVE_MBEDTLS */
#endif /* EAGLEOS_TLS_CLIENT_H */
