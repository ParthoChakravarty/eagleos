#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

static struct netdev *netdevs[NET_MAX_DEVS];
static size_t netdev_total = 0;
static spinlock_t netdev_lock;
static bool net_rx_started = false;

void net_init(void)
{
    spinlock_init(&netdev_lock);
    netdev_total = 0;
    net_rx_started = false;
    memset(netdevs, 0, sizeof(netdevs));
    arp_init();
    icmp_init();
    udp_init();
    tcp_init();
}

bool netdev_register(struct netdev *dev)
{
    if (dev == NULL || dev->ops == NULL || dev->ops->send_frame == NULL) {
        return false;
    }

    uint64_t irq = spinlock_irq_save(&netdev_lock);
    if (netdev_total >= NET_MAX_DEVS) {
        spinlock_irq_restore(&netdev_lock, irq);
        return false;
    }
    netdevs[netdev_total++] = dev;
    spinlock_irq_restore(&netdev_lock, irq);
    return true;
}

size_t netdev_count(void)
{
    uint64_t irq = spinlock_irq_save(&netdev_lock);
    size_t n = netdev_total;
    spinlock_irq_restore(&netdev_lock, irq);
    return n;
}

struct netdev *netdev_get(size_t index)
{
    uint64_t irq = spinlock_irq_save(&netdev_lock);
    struct netdev *dev = (index < netdev_total) ? netdevs[index] : NULL;
    spinlock_irq_restore(&netdev_lock, irq);
    return dev;
}

struct netdev *netdev_find(const char *name)
{
    if (name == NULL || name[0] == '\0') { return NULL; }
    uint64_t irq = spinlock_irq_save(&netdev_lock);
    struct netdev *found = NULL;
    for (size_t i = 0; i < netdev_total; i++) {
        if (strcmp(netdevs[i]->name, name) == 0) {
            found = netdevs[i];
            break;
        }
    }
    spinlock_irq_restore(&netdev_lock, irq);
    return found;
}

struct netdev *netdev_default(void)
{
    uint64_t irq = spinlock_irq_save(&netdev_lock);
    struct netdev *best = NULL;
    for (size_t i = 0; i < netdev_total; i++) {
        if (netdevs[i]->up) {
            best = netdevs[i];
            break;
        }
    }
    if (best == NULL && netdev_total > 0U) {
        best = netdevs[0];
    }
    spinlock_irq_restore(&netdev_lock, irq);
    return best;
}

void net_poll(void)
{
    size_t count = netdev_count();
    for (size_t i = 0; i < count; i++) {
        struct netdev *dev = netdev_get(i);
        if (dev != NULL && dev->ops != NULL && dev->ops->poll_rx != NULL) {
            (void)dev->ops->poll_rx(dev);
        }
    }
    tcp_timer_tick();
}

void net_rx_frame(struct netdev *dev, const uint8_t *frame, size_t len)
{
    eth_input(dev, frame, len);
}

static void net_rx_kthread(void *arg)
{
    (void)arg;
    for (;;) {
        net_poll();
        sched_sleep_ms(10ULL);
    }
}

void net_start_rx_thread(void)
{
    if (net_rx_started || netdev_count() == 0U || !sched_is_initialized()) {
        return;
    }
    if (kthread_create("netrx", net_rx_kthread, NULL, false) > 0) {
        net_rx_started = true;
    }
}

int net_get_info(uint32_t index, struct eagleos_net_info *out)
{
    if (out == NULL) { return -EINVAL; }
    struct netdev *dev = netdev_get((size_t)index);
    if (dev == NULL) { return -ENODEV; }

    memset(out, 0, sizeof(*out));
    strlcpy(out->name, dev->name, sizeof(out->name));
    memcpy(out->mac, dev->mac, 6U);
    out->mtu = dev->mtu;
    out->flags = (dev->up ? EAGLEOS_NET_FLAG_UP : 0U) |
                 (dev->link_up ? EAGLEOS_NET_FLAG_LINK : 0U);
    out->ip = dev->ip_addr;
    out->netmask = dev->netmask;
    out->gateway = dev->gateway;
    out->tx_packets = dev->tx_packets;
    out->rx_packets = dev->rx_packets;
    out->tx_bytes = dev->tx_bytes;
    out->rx_bytes = dev->rx_bytes;
    out->tx_errors = dev->tx_errors;
    out->rx_errors = dev->rx_errors;
    return 0;
}

int net_apply_config(const struct eagleos_net_config *cfg)
{
    if (cfg == NULL) { return -EINVAL; }
    struct netdev *dev = (cfg->name[0] != '\0') ? netdev_find(cfg->name) : netdev_default();
    if (dev == NULL) { return -ENODEV; }

    uint64_t irq = spinlock_irq_save(&netdev_lock);
    if ((cfg->set_mask & EAGLEOS_NET_CFG_IP) != 0U) {
        dev->ip_addr = cfg->ip;
    }
    if ((cfg->set_mask & EAGLEOS_NET_CFG_MASK) != 0U) {
        dev->netmask = cfg->netmask;
    }
    if ((cfg->set_mask & EAGLEOS_NET_CFG_GW) != 0U) {
        dev->gateway = cfg->gateway;
    }
    if ((cfg->set_mask & EAGLEOS_NET_CFG_UP) != 0U) {
        dev->up = (cfg->up != 0U);
    }
    spinlock_irq_restore(&netdev_lock, irq);
    return 0;
}
