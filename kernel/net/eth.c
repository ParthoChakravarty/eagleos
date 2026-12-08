#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

struct eth_hdr {
    uint8_t dst[6];
    uint8_t src[6];
    uint16_t ethertype;
} __attribute__((packed));

int eth_send(struct netdev *dev, const uint8_t dst_mac[6], uint16_t ethertype,
             const void *payload, size_t payload_len)
{
    if (dev == NULL || dst_mac == NULL || payload == NULL) {
        return -EINVAL;
    }
    if (payload_len > dev->mtu || sizeof(struct eth_hdr) + payload_len > NET_ETH_MAX_FRAME) {
        return -EMSGSIZE;
    }

    uint8_t frame[NET_ETH_MAX_FRAME];
    struct eth_hdr *hdr = (struct eth_hdr *)frame;
    memcpy(hdr->dst, dst_mac, 6U);
    memcpy(hdr->src, dev->mac, 6U);
    hdr->ethertype = net_htons(ethertype);
    memcpy(frame + sizeof(struct eth_hdr), payload, payload_len);

    return dev->ops->send_frame(dev, frame, sizeof(struct eth_hdr) + payload_len);
}

void eth_input(struct netdev *dev, const uint8_t *frame, size_t len)
{
    if (dev == NULL || frame == NULL || len < sizeof(struct eth_hdr)) {
        return;
    }

    const struct eth_hdr *hdr = (const struct eth_hdr *)frame;
    uint16_t ethertype = net_ntohs(hdr->ethertype);
    const uint8_t *payload = frame + sizeof(struct eth_hdr);
    size_t payload_len = len - sizeof(struct eth_hdr);

    switch (ethertype) {
        case ETHERTYPE_ARP:
            arp_input(dev, payload, payload_len);
            break;
        case ETHERTYPE_IPV4:
            ipv4_input(dev, payload, payload_len);
            break;
        default:
            break;
    }
}
