/*
 * EagleOS v0.20.0 — RFC 4330 SNTPv4 Network Time Sync Client (/bin/ntpdate)
 * Queries UDP port 123 (default: pool.ntp.org) and updates CLOCK_REALTIME via
 * SYS_CLOCK_SETTIME so HTTPS/TLS X.509 certificate validity dates stay accurate.
 */
#include <eagleos/syscall.h>

#include <arpa/inet.h>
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
#include <time.h>
#include <unistd.h>

#define NTP_PORT             123U
#define NTP_UNIX_EPOCH_DELTA 2208988800ULL /* Seconds between 1900-01-01 and 1970-01-01 */
#define NTP_DEFAULT_SERVER   "pool.ntp.org"

struct ntp_packet {
    uint8_t  li_vn_mode;
    uint8_t  stratum;
    uint8_t  poll;
    int8_t   precision;
    uint32_t root_delay;
    uint32_t root_dispersion;
    uint32_t ref_id;
    uint32_t ref_ts_sec;
    uint32_t ref_ts_frac;
    uint32_t orig_ts_sec;
    uint32_t orig_ts_frac;
    uint32_t rx_ts_sec;
    uint32_t rx_ts_frac;
    uint32_t tx_ts_sec;
    uint32_t tx_ts_frac;
} __attribute__((packed));

_Static_assert(sizeof(struct ntp_packet) == 48U, "NTP packet must be 48 bytes");

static int64_t eagleos_clock_settime(int clock_id, const struct eagleos_timespec *ts)
{
#if defined(__x86_64__) && defined(__eagleos__)
    int64_t ret;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"((uint64_t)SYS_CLOCK_SETTIME),
          "D"((uint64_t)(int64_t)clock_id),
          "S"((uint64_t)(uintptr_t)ts)
        : "rcx", "r11", "memory"
    );
    return ret;
#else
    (void)clock_id; (void)ts;
    return -ENOSYS;
#endif
}

static void format_utc(int64_t epoch_sec, char *out, size_t cap)
{
    int64_t z = (epoch_sec >= 0 ? epoch_sec : (epoch_sec - 86399LL)) / 86400LL;
    int64_t sod = epoch_sec - z * 86400LL;
    int hh = (int)(sod / 3600LL);
    int mm = (int)((sod % 3600LL) / 60LL);
    int ss = (int)(sod % 60LL);

    /* Howard Hinnant civil_from_days */
    z += 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    unsigned doe = (unsigned)(z - era * 146097LL);
    unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int64_t y = (int64_t)yoe + era * 400LL;
    unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    unsigned mp = (5U * doy + 2U) / 153U;
    unsigned d = doy - (153U * mp + 2U) / 5U + 1U;
    unsigned m = mp + (mp < 10U ? 3U : (unsigned)-9);
    y += (m <= 2U) ? 1LL : 0LL;

    snprintf(out, cap, "%04lld-%02u-%02u %02d:%02d:%02d UTC",
             (long long)y, m, d, hh, mm, ss);
}

static void usage(void)
{
    fprintf(stderr, "Usage: ntpdate [-q] [-s server] [server]\n");
    fprintf(stderr, "  -q         Query server and print offset without updating system clock\n");
    fprintf(stderr, "  -s server  NTP server hostname or IPv4 (default: %s)\n", NTP_DEFAULT_SERVER);
}

int main(int argc, char **argv)
{
    bool query_only = false;
    const char *server = NTP_DEFAULT_SERVER;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        }
        if (strcmp(argv[i], "-q") == 0) {
            query_only = true;
            continue;
        }
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            server = argv[++i];
            continue;
        }
        if (argv[i][0] == '-') {
            usage();
            return 1;
        }
        server = argv[i];
    }

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(NTP_PORT);

    if (inet_pton(AF_INET, server, &dst.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        int rc = getaddrinfo(server, NULL, &hints, &res);
        if (rc != 0 || res == NULL) {
            fprintf(stderr, "ntpdate: failed to resolve '%s' (run dhcpc first?)\n", server);
            return 1;
        }
        dst.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    uint32_t ip_h = ntohl(dst.sin_addr.s_addr);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("ntpdate: socket");
        return 1;
    }

    struct timeval tv = { .tv_sec = 4, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct ntp_packet req;
    memset(&req, 0, sizeof(req));
    req.li_vn_mode = 0x23U; /* LI=0, VN=4, Mode=3 (Client) */

    struct ntp_packet rep;
    bool got_reply = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (sendto(fd, &req, sizeof(req), 0, (const struct sockaddr *)&dst, sizeof(dst)) != (ssize_t)sizeof(req)) {
            perror("ntpdate: sendto");
            close(fd);
            return 1;
        }
        memset(&rep, 0, sizeof(rep));
        ssize_t n = recvfrom(fd, &rep, sizeof(rep), 0, NULL, NULL);
        if (n >= (ssize_t)sizeof(rep)) {
            uint8_t mode = rep.li_vn_mode & 0x07U;
            if ((mode == 4U || mode == 5U) && rep.stratum > 0U && rep.tx_ts_sec != 0U) {
                got_reply = true;
                break;
            }
        }
    }
    close(fd);

    if (!got_reply) {
        fprintf(stderr, "ntpdate: no valid SNTPv4 response from %s (%u.%u.%u.%u)\n",
                server, (ip_h >> 24) & 0xFFU, (ip_h >> 16) & 0xFFU,
                (ip_h >> 8) & 0xFFU, ip_h & 0xFFU);
        return 1;
    }

    uint32_t ntp_sec  = ntohl(rep.tx_ts_sec);
    uint32_t ntp_frac = ntohl(rep.tx_ts_frac);
    if ((uint64_t)ntp_sec < NTP_UNIX_EPOCH_DELTA) {
        fprintf(stderr, "ntpdate: invalid NTP timestamp (%u)\n", ntp_sec);
        return 1;
    }

    int64_t unix_sec  = (int64_t)((uint64_t)ntp_sec - NTP_UNIX_EPOCH_DELTA);
    int64_t unix_nsec = (int64_t)(((uint64_t)ntp_frac * 1000000000ULL) >> 32);

    struct timespec before;
    memset(&before, 0, sizeof(before));
    (void)clock_gettime(CLOCK_REALTIME, &before);
    int64_t offset_ms = (unix_sec - (int64_t)before.tv_sec) * 1000LL +
                        (unix_nsec - (int64_t)before.tv_nsec) / 1000000LL;

    char utc_str[48];
    format_utc(unix_sec, utc_str, sizeof(utc_str));
    printf("ntpdate: server %s (%u.%u.%u.%u) stratum %u\n",
           server, (ip_h >> 24) & 0xFFU, (ip_h >> 16) & 0xFFU,
           (ip_h >> 8) & 0xFFU, ip_h & 0xFFU, (unsigned)rep.stratum);
    printf("ntpdate: %s (offset %+lld.%03lld s)\n",
           utc_str, (long long)(offset_ms / 1000LL),
           (long long)((offset_ms < 0 ? -offset_ms : offset_ms) % 1000LL));

    if (!query_only) {
        struct eagleos_timespec set_ts;
        set_ts.tv_sec  = unix_sec;
        set_ts.tv_nsec = unix_nsec;
        int64_t rc = eagleos_clock_settime(EAGLEOS_CLOCK_REALTIME, &set_ts);
        if (rc != 0) {
            fprintf(stderr, "ntpdate: clock_settime failed (rc=%lld)\n", (long long)rc);
            return 1;
        }
        printf("ntpdate: system clock synchronized.\n");
    }
    return 0;
}
