#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

#define IPV4_HDR_MIN_LEN 20U
#define IPV4_DEFAULT_TTL 64U

struct ipv4_hdr {
    uint8_t ver_ihl;
    uint8_t tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t ttl;
    uint8_t proto;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
} __attribute__((packed));

static volatile uint32_t ipv4_next_id = 1U;
static const uint8_t eth_broadcast[6] = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU };

uint16_t net_checksum_be(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = 0U;

    while (len >= 2U) {
        uint16_t word = (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
        sum += word;
        p += 2;
        len -= 2U;
    }
    if (len == 1U) {
        sum += (uint32_t)((uint16_t)p[0] << 8);
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFU);
}

int ipv4_send(struct netdev *dev, uint32_t dst_ip, uint8_t proto,
              const void *payload, size_t payload_len)
{
    if (payload == NULL || payload_len == 0U) {
        return -EINVAL;
    }
    if (sizeof(struct ipv4_hdr) + payload_len > NET_ETH_MTU) {
        return -EMSGSIZE;
    }

    bool is_bcast = (dst_ip == 0xFFFFFFFFU);
    bool is_loopback = ((dst_ip >> 24) == 127U) ||
                       (dev != NULL && dev->ip_addr != 0U && dst_ip == dev->ip_addr);

    if (!is_loopback) {
        if (dev == NULL) { return -ENODEV; }
        if (!dev->up) { return -ENETDOWN; }
        if (!is_bcast && dev->ip_addr == 0U) { return -ENETUNREACH; }
    }

    uint8_t packet[NET_ETH_MTU];
    struct ipv4_hdr *hdr = (struct ipv4_hdr *)packet;
    memset(hdr, 0, sizeof(*hdr));

    uint32_t src_ip = is_loopback ? dst_ip : dev->ip_addr;
    uint16_t total_len = (uint16_t)(sizeof(struct ipv4_hdr) + payload_len);
    uint16_t pkt_id = (uint16_t)__atomic_add_fetch(&ipv4_next_id, 1U, __ATOMIC_RELAXED);

    hdr->ver_ihl = 0x45U;
    hdr->tos = 0U;
    hdr->total_len = net_htons(total_len);
    hdr->id = net_htons(pkt_id);
    hdr->frag_off = net_htons(0x4000U); /* Don't Fragment */
    hdr->ttl = IPV4_DEFAULT_TTL;
    hdr->proto = proto;
    hdr->checksum = 0U;
    hdr->src_ip = net_htonl(src_ip);
    hdr->dst_ip = net_htonl(dst_ip);
    hdr->checksum = net_htons(net_checksum_be(hdr, sizeof(*hdr)));

    memcpy(packet + sizeof(*hdr), payload, payload_len);

    if (is_loopback) {
        ipv4_input(dev, packet, total_len);
        return 0;
    }

    if (is_bcast) {
        return eth_send(dev, eth_broadcast, ETHERTYPE_IPV4, packet, total_len);
    }

    /* Route selection: direct if on-subnet, otherwise via default gateway. */
    uint32_t next_hop = dst_ip;
    if ((dst_ip & dev->netmask) != (dev->ip_addr & dev->netmask)) {
        if (dev->gateway == 0U) {
            return -ENETUNREACH;
        }
        next_hop = dev->gateway;
    }

    uint8_t dst_mac[6];
    int rc = arp_resolve(dev, next_hop, dst_mac, 1000U);
    if (rc < 0) {
        return rc;
    }

    return eth_send(dev, dst_mac, ETHERTYPE_IPV4, packet, total_len);
}

void ipv4_input(struct netdev *dev, const uint8_t *packet, size_t len)
{
    if (packet == NULL || len < IPV4_HDR_MIN_LEN) {
        return;
    }

    struct ipv4_hdr hdr;
    memcpy(&hdr, packet, sizeof(hdr));

    uint8_t version = (uint8_t)(hdr.ver_ihl >> 4);
    size_t ihl = (size_t)(hdr.ver_ihl & 0x0FU) * 4U;
    if (version != 4U || ihl < IPV4_HDR_MIN_LEN || ihl > len) {
        return;
    }

    uint16_t total_len = net_ntohs(hdr.total_len);
    if (total_len < ihl || (size_t)total_len > len) {
        return;
    }

    if (net_checksum_be(packet, ihl) != 0U) {
        if (dev != NULL) { dev->rx_errors++; }
        return;
    }

    /* Drop fragmented IPv4 datagrams. */
    uint16_t frag = net_ntohs(hdr.frag_off);
    if ((frag & 0x3FFFU) != 0U) {
        return;
    }

    uint32_t src_ip = net_ntohl(hdr.src_ip);
    uint32_t dst_ip = net_ntohl(hdr.dst_ip);

    /* Accept loopback, limited broadcast, our IP, subnet broadcast, or unconfigured-DHCP packets. */
    bool accept = ((dst_ip >> 24) == 127U) || (dst_ip == 0xFFFFFFFFU);
    if (!accept && dev != NULL) {
        if (dev->ip_addr == 0U) {
            accept = true; /* Allow unicast DHCP OFFER/ACK before IP assignment */
        } else if (dst_ip == dev->ip_addr) {
            accept = true;
        } else if (dev->netmask != 0U && dst_ip == (dev->ip_addr | ~dev->netmask)) {
            accept = true;
        }
    }
    if (!accept) {
        return;
    }

    const uint8_t *payload = packet + ihl;
    size_t payload_len = (size_t)total_len - ihl;

    switch (hdr.proto) {
        case IP_PROTO_ICMP:
            icmp_input(dev, src_ip, dst_ip, hdr.ttl, payload, payload_len);
            break;
        case IP_PROTO_UDP:
            udp_input(dev, src_ip, dst_ip, payload, payload_len);
            break;
        case IP_PROTO_TCP:
            tcp_input(dev, src_ip, dst_ip, payload, payload_len);
            break;
        default:
            break;
    }
}
