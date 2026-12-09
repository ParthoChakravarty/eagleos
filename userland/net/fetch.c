/*
 * EagleOS v0.20.0 HTTP/1.1 & HTTPS/TLS Client (/bin/fetch)
 * Supports HTTP and HTTPS (TLS 1.2 / 1.3 via mbedTLS 3.6.x + SNI + CA bundle),
 * Content-Length, Transfer-Encoding: chunked, Connection: close,
 * HTTP/HTTPS 301/302/303/307/308 redirects, -o outfile, -i, -k, --cacert, -v.
 */
#include "tls_client.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_REDIRECTS 6

static int ascii_strncasecmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb || ca == 0) { return ca - cb; }
    }
    return 0;
}

static bool parse_url(const char *url, bool *is_https,
                      char *host, size_t host_cap,
                      char *port, size_t port_cap,
                      char *path, size_t path_cap)
{
    const char *p = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        *is_https = true;
        p = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        *is_https = false;
        p = url + 7;
    } else {
        fprintf(stderr, "fetch: URL must start with http:// or https:// : %s\n", url);
        return false;
    }

    const char *slash = strchr(p, '/');
    size_t auth_len = slash ? (size_t)(slash - p) : strlen(p);
    if (auth_len == 0U || auth_len >= host_cap) {
        fprintf(stderr, "fetch: invalid host in URL: %s\n", url);
        return false;
    }

    const char *colon = memchr(p, ':', auth_len);
    if (colon != NULL) {
        size_t hlen = (size_t)(colon - p);
        size_t plen = auth_len - hlen - 1U;
        if (hlen == 0U || plen == 0U || plen >= port_cap) {
            fprintf(stderr, "fetch: invalid host:port in URL: %s\n", url);
            return false;
        }
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        memcpy(port, colon + 1, plen);
        port[plen] = '\0';
    } else {
        memcpy(host, p, auth_len);
        host[auth_len] = '\0';
        snprintf(port, port_cap, "%s", *is_https ? "443" : "80");
    }

    if (slash != NULL) {
        size_t path_len = strlen(slash);
        if (path_len >= path_cap) { path_len = path_cap - 1U; }
        memcpy(path, slash, path_len);
        path[path_len] = '\0';
    } else {
        snprintf(path, path_cap, "/");
    }
    return true;
}

static int connect_host(const char *host, const char *port_str)
{
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    unsigned long pnum = strtoul(port_str, NULL, 10);
    if (pnum == 0UL || pnum > 65535UL) {
        fprintf(stderr, "fetch: invalid port: %s\n", port_str);
        return -1;
    }
    sin.sin_port = htons((uint16_t)pnum);

    if (inet_pton(AF_INET, host, &sin.sin_addr) != 1) {
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *res = NULL;
        int rc = getaddrinfo(host, NULL, &hints, &res);
        if (rc != 0 || res == NULL) {
            fprintf(stderr, "fetch: could not resolve host '%s' (rc=%d)\n", host, rc);
            return -1;
        }
        struct sockaddr_in *resolved = (struct sockaddr_in *)res->ai_addr;
        sin.sin_addr = resolved->sin_addr;
        freeaddrinfo(res);
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("fetch: socket");
        return -1;
    }

    struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        perror("fetch: connect");
        close(fd);
        return -1;
    }
    return fd;
}

struct stream_reader {
    struct eagle_tls_conn *conn;
    uint8_t buf[4096];
    size_t pos;
    size_t len;
};

static int sr_getc(struct stream_reader *sr)
{
    if (sr->pos >= sr->len) {
        ssize_t n = eagle_tls_recv(sr->conn, sr->buf, sizeof(sr->buf));
        if (n <= 0) { return -1; }
        sr->pos = 0U;
        sr->len = (size_t)n;
    }
    return (int)sr->buf[sr->pos++];
}

static bool sr_readline(struct stream_reader *sr, char *line, size_t cap)
{
    size_t i = 0U;
    for (;;) {
        int c = sr_getc(sr);
        if (c < 0) {
            if (i == 0U) { return false; }
            break;
        }
        if (c == '\n') { break; }
        if (c != '\r' && i + 1U < cap) {
            line[i++] = (char)c;
        }
    }
    line[i] = '\0';
    return true;
}

static size_t sr_read(struct stream_reader *sr, uint8_t *dst, size_t count)
{
    if (sr->pos < sr->len) {
        size_t avail = sr->len - sr->pos;
        size_t take = (avail < count) ? avail : count;
        memcpy(dst, sr->buf + sr->pos, take);
        sr->pos += take;
        return take;
    }
    ssize_t n = eagle_tls_recv(sr->conn, dst, count);
    return (n > 0) ? (size_t)n : 0U;
}

static bool decode_chunked(struct stream_reader *sr, FILE *out, uint64_t *bytes_out)
{
    char line[128];
    uint8_t tmp[4096];
    for (;;) {
        if (!sr_readline(sr, line, sizeof(line))) { return false; }
        char *semi = strchr(line, ';');
        if (semi != NULL) { *semi = '\0'; }
        char *endp = NULL;
        unsigned long chunk_size = strtoul(line, &endp, 16);
        if (endp == line) { return false; }
        if (chunk_size == 0UL) {
            while (sr_readline(sr, line, sizeof(line)) && line[0] != '\0') {}
            return true;
        }
        size_t rem = (size_t)chunk_size;
        while (rem > 0U) {
            size_t want = (rem < sizeof(tmp)) ? rem : sizeof(tmp);
            size_t got = sr_read(sr, tmp, want);
            if (got == 0U) { return false; }
            if (fwrite(tmp, 1U, got, out) != got) { return false; }
            *bytes_out += (uint64_t)got;
            rem -= got;
        }
        (void)sr_readline(sr, line, sizeof(line));
    }
}

static void usage(void)
{
    fprintf(stderr, "Usage: fetch [-o outfile] [-i] [-k|--insecure] [--cacert file] [-v] http(s)://host[:port][/path]\n");
    fprintf(stderr, "       TLS support: %s\n", eagle_tls_available() ? "mbedTLS 3.6 (TLS 1.2/1.3)" : "disabled (build ports/mbedtls.sh)");
}

int main(int argc, char **argv)
{
    const char *out_path = NULL;
    const char *start_url = NULL;
    const char *ca_path = NULL;
    bool show_headers = false;
    bool insecure = false;
    bool verbose = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        }
        if (strcmp(argv[i], "-i") == 0) { show_headers = true; continue; }
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) { verbose = true; continue; }
        if (strcmp(argv[i], "-k") == 0 || strcmp(argv[i], "--insecure") == 0) { insecure = true; continue; }
        if (strcmp(argv[i], "--cacert") == 0 && i + 1 < argc) { ca_path = argv[++i]; continue; }
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) { out_path = argv[++i]; continue; }
        if (argv[i][0] == '-') { usage(); return 1; }
        start_url = argv[i];
    }

    if (start_url == NULL) {
        usage();
        return 1;
    }

    char cur_url[1024];
    size_t ulen = strlen(start_url);
    if (ulen >= sizeof(cur_url)) {
        fprintf(stderr, "fetch: URL too long\n");
        return 1;
    }
    memcpy(cur_url, start_url, ulen + 1U);

    for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
        bool is_https = false;
        char host[256], port[16], path[768];
        if (!parse_url(cur_url, &is_https, host, sizeof(host), port, sizeof(port), path, sizeof(path))) {
            return 1;
        }

        int fd = connect_host(host, port);
        if (fd < 0) { return 1; }

        struct eagle_tls_conn conn;
        eagle_tls_init(&conn, fd);
        if (is_https) {
            if (!eagle_tls_handshake(&conn, host, ca_path, insecure, verbose, "fetch")) {
                eagle_tls_close(&conn);
                return 1;
            }
        }

        char req[1400];
        bool default_port = (is_https && strcmp(port, "443") == 0) ||
                            (!is_https && strcmp(port, "80") == 0);
        int req_len;
        if (default_port) {
            req_len = snprintf(req, sizeof(req),
                "GET %s HTTP/1.1\r\n"
                "Host: %s\r\n"
                "User-Agent: EagleOS-fetch/0.20.0\r\n"
                "Accept: */*\r\n"
                "Connection: close\r\n\r\n",
                path, host);
        } else {
            req_len = snprintf(req, sizeof(req),
                "GET %s HTTP/1.1\r\n"
                "Host: %s:%s\r\n"
                "User-Agent: EagleOS-fetch/0.20.0\r\n"
                "Accept: */*\r\n"
                "Connection: close\r\n\r\n",
                path, host, port);
        }
        if (req_len <= 0 || (size_t)req_len >= sizeof(req)) {
            fprintf(stderr, "fetch: HTTP request too large\n");
            eagle_tls_close(&conn);
            return 1;
        }

        if (!eagle_tls_send_all(&conn, req, (size_t)req_len)) {
            fprintf(stderr, "fetch: failed to send HTTP request\n");
            eagle_tls_close(&conn);
            return 1;
        }

        struct stream_reader sr;
        memset(&sr, 0, sizeof(sr));
        sr.conn = &conn;

        char status_line[256];
        if (!sr_readline(&sr, status_line, sizeof(status_line))) {
            fprintf(stderr, "fetch: empty HTTP response\n");
            eagle_tls_close(&conn);
            return 1;
        }

        int status_code = 0;
        const char *sp = strchr(status_line, ' ');
        if (sp != NULL) { status_code = atoi(sp + 1); }

        if (show_headers) { printf("%s\n", status_line); }

        bool has_content_len = false;
        uint64_t content_len = 0ULL;
        bool is_chunked = false;
        char location[768] = { 0 };

        char hline[1024];
        while (sr_readline(&sr, hline, sizeof(hline))) {
            if (hline[0] == '\0') { break; }
            if (show_headers) { printf("%s\n", hline); }

            if (ascii_strncasecmp(hline, "Content-Length:", 15) == 0) {
                const char *v = hline + 15;
                while (*v == ' ' || *v == '\t') { v++; }
                content_len = (uint64_t)strtoull(v, NULL, 10);
                has_content_len = true;
            } else if (ascii_strncasecmp(hline, "Transfer-Encoding:", 18) == 0) {
                const char *v = hline + 18;
                while (*v) {
                    if (ascii_strncasecmp(v, "chunked", 7) == 0) {
                        is_chunked = true;
                        break;
                    }
                    v++;
                }
            } else if (ascii_strncasecmp(hline, "Location:", 9) == 0) {
                const char *v = hline + 9;
                while (*v == ' ' || *v == '\t') { v++; }
                size_t llen = strlen(v);
                if (llen >= sizeof(location)) { llen = sizeof(location) - 1U; }
                memcpy(location, v, llen);
                location[llen] = '\0';
            }
        }
        if (show_headers) { printf("\n"); }

        if ((status_code == 301 || status_code == 302 || status_code == 303 ||
             status_code == 307 || status_code == 308) && location[0] != '\0') {
            eagle_tls_close(&conn);
            if (hop == MAX_REDIRECTS) {
                fprintf(stderr, "fetch: too many redirects\n");
                return 1;
            }
            const char *scheme = is_https ? "https" : "http";
            if (strncmp(location, "http://", 7) == 0 || strncmp(location, "https://", 8) == 0) {
                snprintf(cur_url, sizeof(cur_url), "%.1023s", location);
            } else if (location[0] == '/') {
                snprintf(cur_url, sizeof(cur_url), "%s://%.255s:%.15s%.700s", scheme, host, port, location);
            } else {
                snprintf(cur_url, sizeof(cur_url), "%s://%.255s:%.15s/%.700s", scheme, host, port, location);
            }
            fprintf(stderr, "fetch: redirect (%d) -> %s\n", status_code, cur_url);
            continue;
        }

        FILE *out = stdout;
        if (out_path != NULL) {
            out = fopen(out_path, "wb");
            if (out == NULL) {
                perror("fetch: fopen");
                eagle_tls_close(&conn);
                return 1;
            }
        }

        uint64_t total_bytes = 0ULL;
        bool body_ok = true;
        if (is_chunked) {
            body_ok = decode_chunked(&sr, out, &total_bytes);
        } else if (has_content_len) {
            uint8_t tmp[4096];
            uint64_t rem = content_len;
            while (rem > 0ULL) {
                size_t want = (rem < sizeof(tmp)) ? (size_t)rem : sizeof(tmp);
                size_t got = sr_read(&sr, tmp, want);
                if (got == 0U) { body_ok = false; break; }
                if (fwrite(tmp, 1U, got, out) != got) { body_ok = false; break; }
                total_bytes += (uint64_t)got;
                rem -= (uint64_t)got;
            }
        } else {
            uint8_t tmp[4096];
            for (;;) {
                size_t got = sr_read(&sr, tmp, sizeof(tmp));
                if (got == 0U) { break; }
                if (fwrite(tmp, 1U, got, out) != got) { body_ok = false; break; }
                total_bytes += (uint64_t)got;
            }
        }

        if (out_path != NULL) { fclose(out); }
        eagle_tls_close(&conn);

        if (!body_ok) {
            fprintf(stderr, "fetch: truncated response body (%llu bytes read)\n",
                    (unsigned long long)total_bytes);
            return 1;
        }
        if (out_path != NULL) {
            fprintf(stderr, "fetch: %s %d — saved %llu bytes -> %s\n",
                    is_https ? "HTTPS" : "HTTP",
                    status_code, (unsigned long long)total_bytes, out_path);
        }
        return (status_code >= 200 && status_code < 400) ? 0 : 1;
    }

    return 1;
}
