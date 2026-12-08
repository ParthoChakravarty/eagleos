#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define ARP_TABLE_SIZE  32U
#define ARP_HTYPE_ETH   1U
#define ARP_PTYPE_IPV4  0x0800U
#define ARP_OP_REQUEST  1U
#define ARP_OP_REPLY    2U
#define ARP_TTL_TICKS   (300ULL * TIMER_HZ)

struct arp_packet {
    uint16_t htype;
    uint16_t ptype;
    uint8_t hlen;
    uint8_t plen;
    uint16_t oper;
    uint8_t sha[6];
    uint32_t spa;
    uint8_t tha[6];
    uint32_t tpa;
} __attribute__((packed));

struct arp_slot {
    bool valid;
    uint32_t ip;
    uint8_t mac[6];
    uint64_t stamp_tick;
};

static struct arp_slot arp_table[ARP_TABLE_SIZE];
static spinlock_t arp_lock;

static const uint8_t mac_broadcast[6] = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU };

void arp_init(void)
{
    spinlock_init(&arp_lock);
    memset(arp_table, 0, sizeof(arp_table));
}

static void arp_update(uint32_t ip, const uint8_t mac[6])
{
    if (ip == 0U || ip == 0xFFFFFFFFU) { return; }

    uint64_t now = timer_get_ticks();
    uint64_t irq = spinlock_irq_save(&arp_lock);

    size_t victim = 0U;
    uint64_t oldest_tick = UINT64_MAX;
    bool found_free = false;

    for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip) {
            memcpy(arp_table[i].mac, mac, 6U);
            arp_table[i].stamp_tick = now;
            spinlock_irq_restore(&arp_lock, irq);
            return;
        }
        if (!arp_table[i].valid && !found_free) {
            victim = i;
            found_free = true;
        } else if (!found_free && arp_table[i].stamp_tick < oldest_tick) {
            oldest_tick = arp_table[i].stamp_tick;
            victim = i;
        }
    }

    arp_table[victim].valid = true;
    arp_table[victim].ip = ip;
    memcpy(arp_table[victim].mac, mac, 6U);
    arp_table[victim].stamp_tick = now;
    spinlock_irq_restore(&arp_lock, irq);
}

static bool arp_lookup(uint32_t ip, uint8_t mac_out[6])
{
    uint64_t now = timer_get_ticks();
    uint64_t irq = spinlock_irq_save(&arp_lock);
    for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip) {
            if (now - arp_table[i].stamp_tick <= ARP_TTL_TICKS) {
                memcpy(mac_out, arp_table[i].mac, 6U);
                spinlock_irq_restore(&arp_lock, irq);
                return true;
            }
            arp_table[i].valid = false;
        }
    }
    spinlock_irq_restore(&arp_lock, irq);
    return false;
}

int arp_send_request(struct netdev *dev, uint32_t target_ip)
{
    if (dev == NULL || !dev->up) { return -ENETDOWN; }

    struct arp_packet pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.htype = net_htons(ARP_HTYPE_ETH);
    pkt.ptype = net_htons(ARP_PTYPE_IPV4);
    pkt.hlen = 6U;
    pkt.plen = 4U;
    pkt.oper = net_htons(ARP_OP_REQUEST);
    memcpy(pkt.sha, dev->mac, 6U);
    pkt.spa = net_htonl(dev->ip_addr);
    memset(pkt.tha, 0, 6U);
    pkt.tpa = net_htonl(target_ip);

    return eth_send(dev, mac_broadcast, ETHERTYPE_ARP, &pkt, sizeof(pkt));
}

void arp_input(struct netdev *dev, const uint8_t *payload, size_t len)
{
    if (dev == NULL || payload == NULL || len < sizeof(struct arp_packet)) {
        return;
    }

    struct arp_packet pkt;
    memcpy(&pkt, payload, sizeof(pkt));

    if (net_ntohs(pkt.htype) != ARP_HTYPE_ETH ||
        net_ntohs(pkt.ptype) != ARP_PTYPE_IPV4 ||
        pkt.hlen != 6U || pkt.plen != 4U) {
        return;
    }

    uint32_t spa = net_ntohl(pkt.spa);
    uint32_t tpa = net_ntohl(pkt.tpa);
    uint16_t oper = net_ntohs(pkt.oper);

    /* Passively learn sender MAC/IP from any valid ARP packet. */
    arp_update(spa, pkt.sha);

    if (oper == ARP_OP_REQUEST && dev->ip_addr != 0U && tpa == dev->ip_addr) {
        struct arp_packet reply;
        memset(&reply, 0, sizeof(reply));
        reply.htype = net_htons(ARP_HTYPE_ETH);
        reply.ptype = net_htons(ARP_PTYPE_IPV4);
        reply.hlen = 6U;
        reply.plen = 4U;
        reply.oper = net_htons(ARP_OP_REPLY);
        memcpy(reply.sha, dev->mac, 6U);
        reply.spa = net_htonl(dev->ip_addr);
        memcpy(reply.tha, pkt.sha, 6U);
        reply.tpa = pkt.spa;

        (void)eth_send(dev, pkt.sha, ETHERTYPE_ARP, &reply, sizeof(reply));
    }
}

int arp_resolve(struct netdev *dev, uint32_t target_ip, uint8_t mac_out[6], uint32_t timeout_ms)
{
    if (dev == NULL || mac_out == NULL) { return -EINVAL; }
    if (!dev->up) { return -ENETDOWN; }

    if (target_ip == 0xFFFFFFFFU) {
        memcpy(mac_out, mac_broadcast, 6U);
        return 0;
    }
    if (arp_lookup(target_ip, mac_out)) {
        return 0;
    }

    if (timeout_ms == 0U) { timeout_ms = 1000U; }
    uint64_t wait_ticks = ((uint64_t)timeout_ms * TIMER_HZ + 999ULL) / 1000ULL;
    if (wait_ticks == 0ULL) { wait_ticks = 1ULL; }

    uint64_t start = timer_get_ticks();
    uint64_t deadline = start + wait_ticks;
    uint64_t last_send = 0ULL;

    for (;;) {
        uint64_t now = timer_get_ticks();
        if (last_send == 0ULL || (now - last_send) >= (TIMER_HZ / 4ULL)) {
            int rc = arp_send_request(dev, target_ip);
            if (rc < 0) { return rc; }
            last_send = now ? now : 1ULL;
        }

        net_poll();
        if (arp_lookup(target_ip, mac_out)) {
            return 0;
        }
        if (sched_has_pending_fatal_signal()) {
            return -EINTR;
        }
        if (timer_get_ticks() >= deadline) {
            return -EHOSTUNREACH;
        }
        sched_sleep_ms(10ULL);
    }
}

size_t arp_snapshot(struct arp_entry_info *out, size_t max_entries)
{
    if (out == NULL || max_entries == 0U) { return 0U; }
    uint64_t now = timer_get_ticks();
    uint64_t irq = spinlock_irq_save(&arp_lock);
    size_t n = 0;
    for (size_t i = 0; i < ARP_TABLE_SIZE && n < max_entries; i++) {
        if (!arp_table[i].valid) { continue; }
        out[n].ip = arp_table[i].ip;
        memcpy(out[n].mac, arp_table[i].mac, 6U);
        out[n].pad = 0U;
        out[n].age_ticks = now - arp_table[i].stamp_tick;
        n++;
    }
    spinlock_irq_restore(&arp_lock, irq);
    return n;
}
