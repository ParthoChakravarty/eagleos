#include <eagleos_user.h>

static bool parse_ipv4(const char *s, uint32_t *out)
{
    if (s == NULL || *s == '\0') { return false; }
    uint32_t parts[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') { return false; }
        uint32_t val = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            val = val * 10U + (uint32_t)(*s - '0');
            if (val > 255U) { return false; }
            s++;
            digits++;
        }
        if (digits == 0) { return false; }
        parts[i] = val;
        if (i < 3) {
            if (*s != '.') { return false; }
            s++;
        }
    }
    if (*s != '\0') { return false; }
    *out = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return true;
}

static void print_ipv4(uint32_t ip)
{
    print_u64((ip >> 24) & 0xFFU); putc_fd(1, '.');
    print_u64((ip >> 16) & 0xFFU); putc_fd(1, '.');
    print_u64((ip >> 8) & 0xFFU);  putc_fd(1, '.');
    print_u64(ip & 0xFFU);
}

static void usage(void)
{
    write_str_fd(2, "Usage: ping [-c count] [-W timeout_ms] <ipv4>\n");
}

int main(int argc, char **argv)
{
    uint64_t count = 4U;
    uint64_t timeout_ms = 2000U;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        }
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            bool ok = false;
            uint64_t v = parse_u64_str(argv[++i], &ok);
            if (!ok || v == 0U || v > 1000U) {
                write_str_fd(2, "ping: invalid count\n");
                return 1;
            }
            count = v;
            continue;
        }
        if (strcmp(argv[i], "-W") == 0 && i + 1 < argc) {
            bool ok = false;
            uint64_t v = parse_u64_str(argv[++i], &ok);
            if (!ok || v == 0U || v > 10000U) {
                write_str_fd(2, "ping: invalid timeout\n");
                return 1;
            }
            timeout_ms = v;
            continue;
        }
        if (argv[i][0] == '-') {
            usage();
            return 1;
        }
        target = argv[i];
    }

    if (target == NULL) {
        usage();
        return 1;
    }

    uint32_t dst_ip = 0;
    if (!parse_ipv4(target, &dst_ip)) {
        write_str_fd(2, "ping: invalid IPv4 address (DNS arrives in Phase 10.2): ");
        write_str_fd(2, target);
        putc_fd(2, '\n');
        return 1;
    }

    print("PING ");
    print_ipv4(dst_ip);
    println(": 56 data bytes");

    uint64_t sent = 0;
    uint64_t recv = 0;
    uint64_t rtt_min = 0;
    uint64_t rtt_max = 0;
    uint64_t rtt_sum = 0;

    for (uint64_t seq = 1U; seq <= count; seq++) {
        struct eagleos_ping_req req;
        memset(&req, 0, sizeof(req));
        req.dst_ip = dst_ip;
        req.seq = (uint16_t)seq;
        req.timeout_ms = (uint32_t)timeout_ms;

        sent++;
        int rc = sys_net_ping(&req);
        if (rc == 0) {
            recv++;
            if (recv == 1U || req.rtt_ms < rtt_min) { rtt_min = req.rtt_ms; }
            if (req.rtt_ms > rtt_max) { rtt_max = req.rtt_ms; }
            rtt_sum += req.rtt_ms;

            print_u64(req.reply_bytes);
            print(" bytes from ");
            print_ipv4(req.reply_ip);
            print(": icmp_seq=");
            print_u64(seq);
            print(" ttl=");
            print_u64(req.reply_ttl);
            if (req.rtt_ms == 0U) {
                println(" time<1 ms");
            } else {
                print(" time=");
                print_u64(req.rtt_ms);
                println(" ms");
            }
        } else if (rc == -ETIMEDOUT) {
            print("Request timeout for icmp_seq ");
            print_u64(seq);
            putc_fd(1, '\n');
        } else if (rc == -EINTR) {
            break;
        } else {
            print_err("ping", target, rc);
            break;
        }

        if (seq < count) {
            (void)sys_sleep_ms(1000ULL);
        }
    }

    print("\n--- ");
    print_ipv4(dst_ip);
    println(" ping statistics ---");
    uint64_t loss = (sent > 0U) ? ((sent - recv) * 100U) / sent : 100U;
    print_u64(sent);
    print(" packets transmitted, ");
    print_u64(recv);
    print(" received, ");
    print_u64(loss);
    print("% packet loss");
    if (recv > 0U) {
        print(", rtt min/avg/max = ");
        print_u64(rtt_min); putc_fd(1, '/');
        print_u64(rtt_sum / recv); putc_fd(1, '/');
        print_u64(rtt_max); println(" ms");
    } else {
        putc_fd(1, '\n');
    }

    return (recv > 0U) ? 0 : 1;
}
