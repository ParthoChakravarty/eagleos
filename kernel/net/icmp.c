#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define ICMP_TYPE_ECHO_REPLY   0U
#define ICMP_TYPE_ECHO_REQUEST 8U
#define ICMP_PING_DATA_LEN     56U
#define ICMP_PING_PKT_LEN      (8U + ICMP_PING_DATA_LEN)

struct icmp_echo_hdr {
    uint8_t type;
    uint8_t code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed));

struct icmp_waiter {
    bool active;
    bool received;
    uint16_t expected_id;
    uint16_t expected_seq;
    uint32_t expected_ip;
    uint32_t reply_ip;
    uint16_t reply_bytes;
    uint8_t reply_ttl;
};

static struct icmp_waiter ping_waiter;
static spinlock_t icmp_lock;
static volatile uint32_t icmp_next_id = 0xE100U;

void icmp_init(void)
{
    spinlock_init(&icmp_lock);
    memset(&ping_waiter, 0, sizeof(ping_waiter));
}

void icmp_input(struct netdev *dev, uint32_t src_ip, uint32_t dst_ip, uint8_t ttl,
                const uint8_t *payload, size_t len)
{
    (void)dst_ip;
    if (payload == NULL || len < sizeof(struct icmp_echo_hdr)) {
        return;
    }
    if (net_checksum_be(payload, len) != 0U) {
        return;
    }

    struct icmp_echo_hdr hdr;
    memcpy(&hdr, payload, sizeof(hdr));

    if (hdr.type == ICMP_TYPE_ECHO_REQUEST && hdr.code == 0U) {
        if (len > NET_ETH_MTU - 20U) { return; }
        uint8_t reply[NET_ETH_MTU - 20U];
        memcpy(reply, payload, len);
        struct icmp_echo_hdr *rh = (struct icmp_echo_hdr *)reply;
        rh->type = ICMP_TYPE_ECHO_REPLY;
        rh->code = 0U;
        rh->checksum = 0U;
        rh->checksum = net_htons(net_checksum_be(reply, len));
        (void)ipv4_send(dev, src_ip, IP_PROTO_ICMP, reply, len);
        return;
    }

    if (hdr.type == ICMP_TYPE_ECHO_REPLY && hdr.code == 0U) {
        uint16_t id = net_ntohs(hdr.id);
        uint16_t seq = net_ntohs(hdr.seq);

        uint64_t irq = spinlock_irq_save(&icmp_lock);
        if (ping_waiter.active && !ping_waiter.received &&
            ping_waiter.expected_id == id &&
            ping_waiter.expected_seq == seq &&
            (ping_waiter.expected_ip == src_ip || ping_waiter.expected_ip == 0xFFFFFFFFU)) {
            ping_waiter.received = true;
            ping_waiter.reply_ip = src_ip;
            ping_waiter.reply_ttl = ttl;
            ping_waiter.reply_bytes = (uint16_t)len;
        }
        spinlock_irq_restore(&icmp_lock, irq);
    }
}

int icmp_ping(struct eagleos_ping_req *req)
{
    if (req == NULL || req->dst_ip == 0U) {
        return -EINVAL;
    }

    struct netdev *dev = netdev_default();
    bool is_loopback = ((req->dst_ip >> 24) == 127U) ||
                       (dev != NULL && dev->ip_addr != 0U && req->dst_ip == dev->ip_addr);
    if (!is_loopback) {
        if (dev == NULL) { return -ENODEV; }
        if (!dev->up) { return -ENETDOWN; }
        if (dev->ip_addr == 0U) { return -ENETUNREACH; }
    }

    uint32_t timeout_ms = req->timeout_ms;
    if (timeout_ms == 0U) { timeout_ms = 2000U; }
    if (timeout_ms > 10000U) { timeout_ms = 10000U; }

    uint16_t id = (uint16_t)(__atomic_add_fetch(&icmp_next_id, 1U, __ATOMIC_RELAXED) & 0xFFFFU);
    if (id == 0U) { id = 1U; }

    uint8_t pkt[ICMP_PING_PKT_LEN];
    struct icmp_echo_hdr *hdr = (struct icmp_echo_hdr *)pkt;
    hdr->type = ICMP_TYPE_ECHO_REQUEST;
    hdr->code = 0U;
    hdr->checksum = 0U;
    hdr->id = net_htons(id);
    hdr->seq = net_htons(req->seq);

    for (size_t i = 0; i < ICMP_PING_DATA_LEN; i++) {
        pkt[sizeof(*hdr) + i] = (uint8_t)('a' + (i % 26U));
    }
    hdr->checksum = net_htons(net_checksum_be(pkt, sizeof(pkt)));

    /* Wait briefly if another thread has an in-flight ping. */
    uint64_t wait_ticks = ((uint64_t)timeout_ms * TIMER_HZ + 999ULL) / 1000ULL;
    if (wait_ticks == 0ULL) { wait_ticks = 1ULL; }

    uint64_t irq = spinlock_irq_save(&icmp_lock);
    ping_waiter.active = true;
    ping_waiter.received = false;
    ping_waiter.expected_id = id;
    ping_waiter.expected_seq = req->seq;
    ping_waiter.expected_ip = req->dst_ip;
    ping_waiter.reply_ip = 0U;
    ping_waiter.reply_ttl = 0U;
    ping_waiter.reply_bytes = 0U;
    spinlock_irq_restore(&icmp_lock, irq);

    uint64_t start_tick = timer_get_ticks();
    int send_rc = ipv4_send(dev, req->dst_ip, IP_PROTO_ICMP, pkt, sizeof(pkt));
    if (send_rc < 0) {
        irq = spinlock_irq_save(&icmp_lock);
        ping_waiter.active = false;
        spinlock_irq_restore(&icmp_lock, irq);
        return send_rc;
    }

    uint64_t deadline = start_tick + wait_ticks;
    uint32_t fast_polls = 0U;

    for (;;) {
        net_poll();

        irq = spinlock_irq_save(&icmp_lock);
        bool done = ping_waiter.received;
        if (done) {
            req->reply_ip = ping_waiter.reply_ip;
            req->reply_ttl = ping_waiter.reply_ttl;
            req->reply_bytes = ping_waiter.reply_bytes;
            ping_waiter.active = false;
        }
        spinlock_irq_restore(&icmp_lock, irq);

        if (done) {
            uint64_t elapsed_ticks = timer_get_ticks() - start_tick;
            req->rtt_ms = (uint32_t)(elapsed_ticks * (1000ULL / TIMER_HZ));
            return 0;
        }

        if (sched_has_pending_fatal_signal()) {
            irq = spinlock_irq_save(&icmp_lock);
            ping_waiter.active = false;
            spinlock_irq_restore(&icmp_lock, irq);
            return -EINTR;
        }

        if (timer_get_ticks() >= deadline) {
            irq = spinlock_irq_save(&icmp_lock);
            ping_waiter.active = false;
            spinlock_irq_restore(&icmp_lock, irq);
            return -ETIMEDOUT;
        }

        if (fast_polls < 16U) {
            fast_polls++;
            sched_yield();
        } else {
            sched_sleep_ms(10ULL);
        }
    }
}
