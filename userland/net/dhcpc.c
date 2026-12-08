/*
 * EagleOS v0.10.0-10.2 User-Space DHCPv4 Client (/bin/dhcpc)
 * Performs RFC 2131 DISCOVER -> OFFER -> REQUEST -> ACK over AF_INET SOCK_DGRAM,
 * configures eth0 via SYS_NET_CONFIG, and writes /etc/resolv.conf.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <eagleos/syscall.h>

#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68
#define DHCP_MAGIC_0     99U
#define DHCP_MAGIC_1     130U
#define DHCP_MAGIC_2     83U
#define DHCP_MAGIC_3     99U

#define DHCP_DISCOVER    1U
#define DHCP_OFFER       2U
#define DHCP_REQUEST     3U
#define DHCP_ACK         5U
#define DHCP_NAK         6U

struct dhcp_packet {
    uint8_t op;
    uint8_t htype;
    uint8_t hlen;
    uint8_t hops;
    uint32_t xid;
    uint16_t secs;
    uint16_t flags;
    uint32_t ciaddr;
    uint32_t yiaddr;
    uint32_t siaddr;
    uint32_t giaddr;
    uint8_t chaddr[16];
    uint8_t sname[64];
    uint8_t file[128];
    uint8_t magic[4];
    uint8_t options[308];
} __attribute__((packed));

static inline int64_t eagle_syscall1(uint64_t num, uint64_t a1)
{
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1) : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t eagle_syscall2(uint64_t num, uint64_t a1, uint64_t a2)
{
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return ret;
}

static void fmt_ipv4(uint32_t ip_host, char out[16])
{
    snprintf(out, 16, "%u.%u.%u.%u",
             (ip_host >> 24) & 0xFFU,
             (ip_host >> 16) & 0xFFU,
             (ip_host >> 8) & 0xFFU,
             ip_host & 0xFFU);
}

struct dhcp_lease {
    uint8_t msg_type;
    uint32_t yiaddr;
    uint32_t server_id;
    uint32_t netmask;
    uint32_t router;
    uint32_t dns;
    uint32_t lease_sec;
};

static bool parse_dhcp_reply(const uint8_t *buf, size_t len, uint32_t expect_xid,
                             const uint8_t mac[6], struct dhcp_lease *out)
{
    if (len < 240U) { return false; }
    const struct dhcp_packet *pkt = (const struct dhcp_packet *)buf;
    if (pkt->op != 2U || pkt->htype != 1U || pkt->hlen != 6U) { return false; }
    if (pkt->xid != expect_xid) { return false; }
    if (memcmp(pkt->chaddr, mac, 6U) != 0) { return false; }
    if (pkt->magic[0] != DHCP_MAGIC_0 || pkt->magic[1] != DHCP_MAGIC_1 ||
        pkt->magic[2] != DHCP_MAGIC_2 || pkt->magic[3] != DHCP_MAGIC_3) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->yiaddr = ntohl(pkt->yiaddr);

    size_t opt_len = len - 240U;
    size_t i = 0;
    while (i < opt_len) {
        uint8_t code = pkt->options[i++];
        if (code == 0U) { continue; }
        if (code == 255U) { break; }
        if (i >= opt_len) { break; }
        uint8_t olen = pkt->options[i++];
        if (i + olen > opt_len) { break; }
        const uint8_t *val = &pkt->options[i];

        if (code == 53U && olen >= 1U) {
            out->msg_type = val[0];
        } else if (code == 1U && olen >= 4U) {
            uint32_t v; memcpy(&v, val, 4U); out->netmask = ntohl(v);
        } else if (code == 3U && olen >= 4U) {
            uint32_t v; memcpy(&v, val, 4U); out->router = ntohl(v);
        } else if (code == 6U && olen >= 4U) {
            uint32_t v; memcpy(&v, val, 4U); out->dns = ntohl(v);
        } else if (code == 51U && olen >= 4U) {
            uint32_t v; memcpy(&v, val, 4U); out->lease_sec = ntohl(v);
        } else if (code == 54U && olen >= 4U) {
            uint32_t v; memcpy(&v, val, 4U); out->server_id = ntohl(v);
        }
        i += olen;
    }

    return out->msg_type != 0U;
}

static size_t build_dhcp_msg(struct dhcp_packet *pkt, uint32_t xid, const uint8_t mac[6],
                             uint8_t msg_type, uint32_t req_ip_host, uint32_t server_id_host)
{
    memset(pkt, 0, sizeof(*pkt));
    pkt->op = 1U;
    pkt->htype = 1U;
    pkt->hlen = 6U;
    pkt->xid = xid;
    pkt->flags = htons(0x8000U);
    memcpy(pkt->chaddr, mac, 6U);
    pkt->magic[0] = DHCP_MAGIC_0;
    pkt->magic[1] = DHCP_MAGIC_1;
    pkt->magic[2] = DHCP_MAGIC_2;
    pkt->magic[3] = DHCP_MAGIC_3;

    size_t pos = 0;
    pkt->options[pos++] = 53U; pkt->options[pos++] = 1U; pkt->options[pos++] = msg_type;

    if (msg_type == DHCP_REQUEST) {
        uint32_t rip_be = htonl(req_ip_host);
        pkt->options[pos++] = 50U; pkt->options[pos++] = 4U;
        memcpy(&pkt->options[pos], &rip_be, 4U); pos += 4U;

        if (server_id_host != 0U) {
            uint32_t sid_be = htonl(server_id_host);
            pkt->options[pos++] = 54U; pkt->options[pos++] = 4U;
            memcpy(&pkt->options[pos], &sid_be, 4U); pos += 4U;
        }
    }

    pkt->options[pos++] = 55U; pkt->options[pos++] = 3U;
    pkt->options[pos++] = 1U;
    pkt->options[pos++] = 3U;
    pkt->options[pos++] = 6U;

    pkt->options[pos++] = 255U;
    return 240U + pos;
}

int main(int argc, char **argv)
{
    const char *iface = (argc >= 2 && argv[1][0] != '-') ? argv[1] : "eth0";

    struct eagleos_net_info info;
    bool found = false;
    for (uint32_t idx = 0; idx < 4U; idx++) {
        if (eagle_syscall2(SYS_NET_INFO, (uint64_t)idx, (uint64_t)(uintptr_t)&info) == 0 &&
            strcmp(info.name, iface) == 0) {
            found = true;
            break;
        }
    }
    if (!found) {
        fprintf(stderr, "dhcpc: interface %s not found\n", iface);
        return 1;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("dhcpc: socket");
        return 1;
    }

    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(DHCP_CLIENT_PORT);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0) {
        perror("dhcpc: bind :68");
        close(fd);
        return 1;
    }

    struct sockaddr_in bcast;
    memset(&bcast, 0, sizeof(bcast));
    bcast.sin_family = AF_INET;
    bcast.sin_port = htons(DHCP_SERVER_PORT);
    bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    uint32_t xid = htonl(0xEA61E000U ^ ((uint32_t)getpid() << 8) ^ (uint32_t)info.mac[5]);

    struct dhcp_packet tx;
    uint8_t rx[600];
    struct dhcp_lease offer;
    bool got_offer = false;

    for (int attempt = 0; attempt < 3 && !got_offer; attempt++) {
        size_t txlen = build_dhcp_msg(&tx, xid, info.mac, DHCP_DISCOVER, 0U, 0U);
        if (sendto(fd, &tx, txlen, 0, (struct sockaddr *)&bcast, sizeof(bcast)) < 0) {
            perror("dhcpc: sendto DISCOVER");
            continue;
        }

        for (int tries = 0; tries < 4; tries++) {
            ssize_t n = recvfrom(fd, rx, sizeof(rx), 0, NULL, NULL);
            if (n < 0) { break; }
            if (parse_dhcp_reply(rx, (size_t)n, xid, info.mac, &offer) &&
                offer.msg_type == DHCP_OFFER && offer.yiaddr != 0U) {
                got_offer = true;
                break;
            }
        }
    }

    if (!got_offer) {
        fprintf(stderr, "dhcpc: no DHCPOFFER received on %s\n", iface);
        close(fd);
        return 1;
    }

    struct dhcp_lease ack;
    bool got_ack = false;
    for (int attempt = 0; attempt < 3 && !got_ack; attempt++) {
        size_t txlen = build_dhcp_msg(&tx, xid, info.mac, DHCP_REQUEST, offer.yiaddr, offer.server_id);
        if (sendto(fd, &tx, txlen, 0, (struct sockaddr *)&bcast, sizeof(bcast)) < 0) {
            perror("dhcpc: sendto REQUEST");
            continue;
        }

        for (int tries = 0; tries < 4; tries++) {
            ssize_t n = recvfrom(fd, rx, sizeof(rx), 0, NULL, NULL);
            if (n < 0) { break; }
            if (parse_dhcp_reply(rx, (size_t)n, xid, info.mac, &ack)) {
                if (ack.msg_type == DHCP_ACK && ack.yiaddr != 0U) {
                    got_ack = true;
                    break;
                }
                if (ack.msg_type == DHCP_NAK) {
                    fprintf(stderr, "dhcpc: server sent DHCPNAK\n");
                    close(fd);
                    return 1;
                }
            }
        }
    }

    close(fd);

    if (!got_ack) {
        fprintf(stderr, "dhcpc: no DHCPACK received on %s\n", iface);
        return 1;
    }

    uint32_t ip = ack.yiaddr;
    uint32_t mask = (ack.netmask != 0U) ? ack.netmask :
                    ((offer.netmask != 0U) ? offer.netmask : 0xFFFFFF00U);
    uint32_t gw = (ack.router != 0U) ? ack.router : offer.router;
    uint32_t dns = (ack.dns != 0U) ? ack.dns : ((offer.dns != 0U) ? offer.dns : gw);

    struct eagleos_net_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "%s", iface);
    cfg.set_mask = EAGLEOS_NET_CFG_IP | EAGLEOS_NET_CFG_MASK | EAGLEOS_NET_CFG_GW | EAGLEOS_NET_CFG_UP;
    cfg.ip = ip;
    cfg.netmask = mask;
    cfg.gateway = gw;
    cfg.up = 1U;

    if (eagle_syscall1(SYS_NET_CONFIG, (uint64_t)(uintptr_t)&cfg) < 0) {
        fprintf(stderr, "dhcpc: failed to apply lease to %s\n", iface);
        return 1;
    }

    char ip_s[16], mask_s[16], gw_s[16], dns_s[16];
    fmt_ipv4(ip, ip_s);
    fmt_ipv4(mask, mask_s);
    fmt_ipv4(gw, gw_s);
    fmt_ipv4(dns, dns_s);

    if (dns != 0U) {
        FILE *fp = fopen("/etc/resolv.conf", "w");
        if (fp != NULL) {
            fprintf(fp, "# Generated by EagleOS dhcpc\nnameserver %s\n", dns_s);
            fclose(fp);
        }
    }

    printf("dhcpc: %s leased %s netmask %s gw %s dns %s (lease %us)\n",
           iface, ip_s, mask_s, gw_s, dns_s, ack.lease_sec);
    return 0;
}
