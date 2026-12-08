/*
 * EagleOS v0.10.0-10.2 DNS Lookup Tool (/bin/nslookup)
 * Queries RFC 1035 A records over AF_INET SOCK_DGRAM using /etc/resolv.conf,
 * and supports --libc to verify mlibc's POSIX getaddrinfo() path.
 */
#include <arpa/inet.h>
#include <ctype.h>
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

struct dns_hdr {
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;
} __attribute__((packed));

static bool read_resolv_nameserver(char out[64])
{
    FILE *fp = fopen("/etc/resolv.conf", "r");
    if (fp == NULL) { return false; }

    char line[128];
    bool ok = false;
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "nameserver", 10) == 0 && isspace((unsigned char)line[10])) {
            char *p = line + 10;
            while (*p && isspace((unsigned char)*p)) { p++; }
            char *end = p;
            while (*end && !isspace((unsigned char)*end)) { end++; }
            *end = '\0';
            if (*p != '\0') {
                size_t nlen = (size_t)(end - p);
                if (nlen >= 64U) { nlen = 63U; }
                memcpy(out, p, nlen);
                out[nlen] = '\0';
                ok = true;
                break;
            }
        }
    }
    fclose(fp);
    return ok;
}

static size_t skip_dns_name(const uint8_t *pkt, size_t len, size_t off)
{
    size_t hops = 0;
    while (off < len && hops < 64U) {
        uint8_t c = pkt[off];
        if (c == 0U) { return off + 1U; }
        if ((c & 0xC0U) == 0xC0U) {
            return (off + 2U <= len) ? (off + 2U) : len;
        }
        off += 1U + (size_t)c;
        hops++;
    }
    return len;
}

static int resolve_via_libc(const char *host)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;

    struct addrinfo *res = NULL;
    int rc = getaddrinfo(host, NULL, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "nslookup: getaddrinfo(%s) failed (rc=%d)\n", host, rc);
        return 1;
    }

    printf("Name (mlibc getaddrinfo): %s\n", host);
    int count = 0;
    for (struct addrinfo *p = res; p != NULL; p = p->ai_next) {
        if (p->ai_family == AF_INET) {
            struct sockaddr_in *sin = (struct sockaddr_in *)p->ai_addr;
            uint32_t ip = ntohl(sin->sin_addr.s_addr);
            printf("Address: %u.%u.%u.%u\n",
                   (ip >> 24) & 0xFFU, (ip >> 16) & 0xFFU, (ip >> 8) & 0xFFU, ip & 0xFFU);
            count++;
        }
    }
    freeaddrinfo(res);
    return (count > 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        fprintf(stderr, "Usage: nslookup [--libc] <hostname> [dns_server_ip]\n");
        return (argc < 2) ? 1 : 0;
    }

    if (strcmp(argv[1], "--libc") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: nslookup --libc <hostname>\n");
            return 1;
        }
        return resolve_via_libc(argv[2]);
    }

    const char *host = argv[1];
    char server[64] = { 0 };
    if (argc >= 3) {
        snprintf(server, sizeof(server), "%s", argv[2]);
    } else if (!read_resolv_nameserver(server)) {
        fprintf(stderr, "nslookup: /etc/resolv.conf missing (run dhcpc first or pass DNS IP)\n");
        return 1;
    }

    struct sockaddr_in srv;
    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(53);
    if (inet_pton(AF_INET, server, &srv.sin_addr) != 1) {
        fprintf(stderr, "nslookup: invalid DNS server IP: %s\n", server);
        return 1;
    }

    uint8_t query[512];
    memset(query, 0, sizeof(query));
    uint16_t qid = (uint16_t)(0x4200U ^ (uint16_t)getpid());

    struct dns_hdr *hdr = (struct dns_hdr *)query;
    hdr->id = htons(qid);
    hdr->flags = htons(0x0100U);
    hdr->qdcount = htons(1U);

    size_t pos = sizeof(*hdr);
    const char *p = host;
    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        size_t lab_len = dot ? (size_t)(dot - p) : strlen(p);
        if (lab_len == 0U || lab_len > 63U || pos + 1U + lab_len + 5U >= sizeof(query)) {
            fprintf(stderr, "nslookup: invalid hostname: %s\n", host);
            return 1;
        }
        query[pos++] = (uint8_t)lab_len;
        memcpy(query + pos, p, lab_len);
        pos += lab_len;
        if (!dot) { break; }
        p = dot + 1;
    }
    query[pos++] = 0U;
    query[pos++] = 0U; query[pos++] = 1U;
    query[pos++] = 0U; query[pos++] = 1U;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("nslookup: socket");
        return 1;
    }

    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (sendto(fd, query, pos, 0, (struct sockaddr *)&srv, sizeof(srv)) < 0) {
        perror("nslookup: sendto");
        close(fd);
        return 1;
    }

    uint8_t resp[512];
    ssize_t n = recvfrom(fd, resp, sizeof(resp), 0, NULL, NULL);
    close(fd);

    if (n < (ssize_t)sizeof(struct dns_hdr)) {
        fprintf(stderr, "nslookup: DNS query timed out (server %s)\n", server);
        return 1;
    }

    struct dns_hdr rh;
    memcpy(&rh, resp, sizeof(rh));
    if (ntohs(rh.id) != qid) {
        fprintf(stderr, "nslookup: mismatched DNS transaction ID\n");
        return 1;
    }

    uint16_t rcode = ntohs(rh.flags) & 0x000FU;
    uint16_t qdcount = ntohs(rh.qdcount);
    uint16_t ancount = ntohs(rh.ancount);

    printf("Server:  %s\n", server);
    printf("Name:    %s\n", host);

    if (rcode != 0U) {
        fprintf(stderr, "nslookup: server returned RCODE=%u\n", (unsigned)rcode);
        return 1;
    }

    size_t off = sizeof(struct dns_hdr);
    for (uint16_t i = 0; i < qdcount && off < (size_t)n; i++) {
        off = skip_dns_name(resp, (size_t)n, off);
        off += 4U;
    }

    int found = 0;
    for (uint16_t i = 0; i < ancount && off + 10U <= (size_t)n; i++) {
        off = skip_dns_name(resp, (size_t)n, off);
        if (off + 10U > (size_t)n) { break; }
        uint16_t rtype = (uint16_t)(((uint16_t)resp[off] << 8) | resp[off + 1U]);
        uint16_t rclass = (uint16_t)(((uint16_t)resp[off + 2U] << 8) | resp[off + 3U]);
        uint32_t ttl = ((uint32_t)resp[off + 4U] << 24) | ((uint32_t)resp[off + 5U] << 16) |
                       ((uint32_t)resp[off + 6U] << 8) | (uint32_t)resp[off + 7U];
        uint16_t rdlen = (uint16_t)(((uint16_t)resp[off + 8U] << 8) | resp[off + 9U]);
        off += 10U;
        if (off + rdlen > (size_t)n) { break; }

        if (rtype == 1U && rclass == 1U && rdlen == 4U) {
            printf("Address: %u.%u.%u.%u (TTL %us)\n",
                   resp[off], resp[off + 1U], resp[off + 2U], resp[off + 3U], ttl);
            found++;
        }
        off += rdlen;
    }

    if (found == 0) {
        printf("No A records returned.\n");
        return 1;
    }
    return 0;
}
