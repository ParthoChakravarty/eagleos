#include <eagleos/virtio_net.h>
#include <eagleos/errno.h>
#include <eagleos/net.h>
#include <eagleos/pci.h>
#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

#define VIRTIO_PCI_VENDOR       0x1AF4U
#define VIRTIO_PCI_DEV_NET      0x1000U /* Legacy / Transitional virtio-net */

/* Legacy VirtIO PCI I/O register offsets */
#define VIRTIO_REG_DEV_FEAT     0x00U
#define VIRTIO_REG_GUEST_FEAT   0x04U
#define VIRTIO_REG_QUEUE_ADDR   0x08U
#define VIRTIO_REG_QUEUE_SIZE   0x0CU
#define VIRTIO_REG_QUEUE_SEL    0x0EU
#define VIRTIO_REG_QUEUE_NOT    0x10U
#define VIRTIO_REG_STATUS       0x12U
#define VIRTIO_REG_ISR          0x13U
#define VIRTIO_REG_NET_MAC      0x14U
#define VIRTIO_REG_NET_STATUS   0x1AU

#define VIRTIO_STATUS_ACK       0x01U
#define VIRTIO_STATUS_DRIVER    0x02U
#define VIRTIO_STATUS_DRIVER_OK 0x04U

#define VIRTIO_NET_F_MAC        (1U << 5)
#define VIRTIO_NET_F_STATUS     (1U << 16)
#define VIRTIO_NET_S_LINK_UP    0x0001U

#define VRING_DESC_F_NEXT       1U
#define VRING_DESC_F_WRITE      2U

#define VNET_QUEUE_RX           0U
#define VNET_QUEUE_TX           1U

#define VNET_RX_SLOTS           32U
#define VNET_TX_SLOTS           16U
#define VNET_SLOT_STRIDE        2048U
#define VNET_TX_POLL_TIMEOUT    2000000U

struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed));

struct vring_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[];
} __attribute__((packed));

/* Legacy VirtIO-net header (MRG_RXBUF not negotiated -> strictly 10 bytes) */
struct virtio_net_hdr {
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
} __attribute__((packed));

struct virtio_vring {
    uint16_t qsize;
    uint16_t last_used_idx;
    struct vring_desc *desc;
    struct vring_avail *avail;
    volatile struct vring_used *used;
    uint8_t *mem;
    size_t pages;
};

struct virtio_net_state {
    uint16_t io_base;
    bool has_status_feat;
    struct virtio_vring rxq;
    struct virtio_vring txq;

    uint16_t rx_count;
    uint8_t *rx_bufs;
    uint64_t rx_bufs_phys;
    size_t rx_buf_pages;

    uint16_t tx_count;
    uint16_t tx_next_slot;
    uint16_t tx_in_flight;
    uint8_t *tx_bufs;
    uint64_t tx_bufs_phys;
    size_t tx_buf_pages;

    spinlock_t rx_lock;
    spinlock_t tx_lock;
    struct netdev dev;
};

static struct virtio_net_state eth0_state;
static bool eth0_online = false;

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline void outw(uint16_t port, uint16_t val)
{
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline void outl(uint16_t port, uint32_t val)
{
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t val;
    __asm__ volatile ("inb %1, %0" : "=a"(val) : "Nd"(port) : "memory");
    return val;
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t val;
    __asm__ volatile ("inw %1, %0" : "=a"(val) : "Nd"(port) : "memory");
    return val;
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t val;
    __asm__ volatile ("inl %1, %0" : "=a"(val) : "Nd"(port) : "memory");
    return val;
}

static size_t align_page(size_t n)
{
    return (n + 4095U) & ~4095U;
}

static bool setup_vring(uint16_t io_base, uint16_t qsel, struct virtio_vring *vq)
{
    memset(vq, 0, sizeof(*vq));
    outw((uint16_t)(io_base + VIRTIO_REG_QUEUE_SEL), qsel);
    uint16_t qsize = inw((uint16_t)(io_base + VIRTIO_REG_QUEUE_SIZE));
    if (qsize < 8U || qsize > 1024U) {
        return false;
    }

    size_t desc_bytes = (size_t)qsize * sizeof(struct vring_desc);
    size_t avail_bytes = 6U + (size_t)qsize * sizeof(uint16_t);
    size_t used_offset = align_page(desc_bytes + avail_bytes);
    size_t used_bytes = align_page(6U + (size_t)qsize * sizeof(struct vring_used_elem));
    size_t total_pages = (used_offset + used_bytes) / PMM_PAGE_SIZE;

    uint8_t *mem = (uint8_t *)pmm_alloc_contiguous_low32(total_pages);
    if (mem == NULL) {
        return false;
    }
    memset(mem, 0, total_pages * PMM_PAGE_SIZE);

    uint64_t phys = pmm_virt_to_phys(mem);
    vq->qsize = qsize;
    vq->last_used_idx = 0U;
    vq->mem = mem;
    vq->pages = total_pages;
    vq->desc = (struct vring_desc *)mem;
    vq->avail = (struct vring_avail *)(mem + desc_bytes);
    vq->used = (volatile struct vring_used *)(mem + used_offset);
    vq->avail->flags = 1U; /* VRING_AVAIL_F_NO_INTERRUPT (poll-driven) */

    outl((uint16_t)(io_base + VIRTIO_REG_QUEUE_ADDR), (uint32_t)(phys >> 12));
    return true;
}

static void reclaim_tx_locked(struct virtio_net_state *st)
{
    while (st->txq.last_used_idx != st->txq.used->idx) {
        st->txq.last_used_idx++;
        if (st->tx_in_flight > 0U) {
            st->tx_in_flight--;
        }
    }
}

static int virtio_net_send(struct netdev *dev, const void *frame, size_t len)
{
    struct virtio_net_state *st = (struct virtio_net_state *)dev->driver_data;
    if (st == NULL || frame == NULL || len == 0U || len > NET_ETH_MAX_FRAME) {
        return -EINVAL;
    }
    if (!dev->up) {
        return -ENETDOWN;
    }

    size_t wire_len = (len < NET_ETH_MIN_FRAME) ? NET_ETH_MIN_FRAME : len;
    if (sizeof(struct virtio_net_hdr) + wire_len > VNET_SLOT_STRIDE) {
        return -EMSGSIZE;
    }

    uint64_t irq = spinlock_irq_save(&st->tx_lock);

    reclaim_tx_locked(st);
    uint32_t spins = 0;
    while (st->tx_in_flight >= st->tx_count) {
        reclaim_tx_locked(st);
        if (st->tx_in_flight < st->tx_count) {
            break;
        }
        if (++spins >= VNET_TX_POLL_TIMEOUT) {
            dev->tx_errors++;
            spinlock_irq_restore(&st->tx_lock, irq);
            return -EIO;
        }
        __asm__ volatile ("pause" ::: "memory");
    }

    uint16_t slot = st->tx_next_slot;
    st->tx_next_slot = (uint16_t)((st->tx_next_slot + 1U) % st->tx_count);

    uint8_t *buf = st->tx_bufs + (size_t)slot * VNET_SLOT_STRIDE;
    memset(buf, 0, sizeof(struct virtio_net_hdr));
    memcpy(buf + sizeof(struct virtio_net_hdr), frame, len);
    if (wire_len > len) {
        memset(buf + sizeof(struct virtio_net_hdr) + len, 0, wire_len - len);
    }

    st->txq.desc[slot].addr = st->tx_bufs_phys + (uint64_t)slot * VNET_SLOT_STRIDE;
    st->txq.desc[slot].len = (uint32_t)(sizeof(struct virtio_net_hdr) + wire_len);
    st->txq.desc[slot].flags = 0U;
    st->txq.desc[slot].next = 0U;

    uint16_t avail_slot = (uint16_t)(st->txq.avail->idx % st->txq.qsize);
    st->txq.avail->ring[avail_slot] = slot;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    st->txq.avail->idx++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    outw((uint16_t)(st->io_base + VIRTIO_REG_QUEUE_NOT), VNET_QUEUE_TX);
    st->tx_in_flight++;

    dev->tx_packets++;
    dev->tx_bytes += wire_len;

    spinlock_irq_restore(&st->tx_lock, irq);
    return 0;
}

static size_t virtio_net_poll_rx(struct netdev *dev)
{
    struct virtio_net_state *st = (struct virtio_net_state *)dev->driver_data;
    if (st == NULL) { return 0U; }

    static uint8_t rx_scratch[NET_ETH_MAX_FRAME + 32U];
    size_t processed = 0;

    for (size_t budget = 0; budget < 32U; budget++) {
        uint64_t irq = spinlock_irq_save(&st->rx_lock);

        if (st->rxq.last_used_idx == st->rxq.used->idx) {
            spinlock_irq_restore(&st->rx_lock, irq);
            break;
        }

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint16_t used_slot = (uint16_t)(st->rxq.last_used_idx % st->rxq.qsize);
        uint32_t desc_id = st->rxq.used->ring[used_slot].id;
        uint32_t total_len = st->rxq.used->ring[used_slot].len;
        st->rxq.last_used_idx++;

        size_t frame_len = 0;
        if (desc_id < st->rx_count) {
            if (total_len > sizeof(struct virtio_net_hdr)) {
                size_t raw_len = (size_t)total_len - sizeof(struct virtio_net_hdr);
                if (raw_len <= sizeof(rx_scratch)) {
                    const uint8_t *src = st->rx_bufs + (size_t)desc_id * VNET_SLOT_STRIDE +
                                         sizeof(struct virtio_net_hdr);
                    memcpy(rx_scratch, src, raw_len);
                    frame_len = raw_len;
                } else {
                    dev->rx_errors++;
                }
            }

            /* Repost descriptor immediately for future RX frames. */
            st->rxq.desc[desc_id].addr = st->rx_bufs_phys + (uint64_t)desc_id * VNET_SLOT_STRIDE;
            st->rxq.desc[desc_id].len = VNET_SLOT_STRIDE;
            st->rxq.desc[desc_id].flags = VRING_DESC_F_WRITE;
            st->rxq.desc[desc_id].next = 0U;

            uint16_t avail_slot = (uint16_t)(st->rxq.avail->idx % st->rxq.qsize);
            st->rxq.avail->ring[avail_slot] = (uint16_t)desc_id;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            st->rxq.avail->idx++;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            outw((uint16_t)(st->io_base + VIRTIO_REG_QUEUE_NOT), VNET_QUEUE_RX);
        }

        if (frame_len > 0U) {
            dev->rx_packets++;
            dev->rx_bytes += frame_len;
        }

        (void)inb((uint16_t)(st->io_base + VIRTIO_REG_ISR));
        spinlock_irq_restore(&st->rx_lock, irq);

        if (frame_len > 0U && dev->up) {
            net_rx_frame(dev, rx_scratch, frame_len);
            processed++;
        }
    }

    return processed;
}

static const struct netdev_ops virtio_net_ops = {
    .send_frame = virtio_net_send,
    .poll_rx = virtio_net_poll_rx
};

bool virtio_net_init(void)
{
    eth0_online = false;
    const struct pci_device *pci = pci_find_device(VIRTIO_PCI_VENDOR, VIRTIO_PCI_DEV_NET);
    if (pci == NULL) {
        return false;
    }

    /* Legacy VirtIO requires an I/O port BAR0 (bit 0 == 1). */
    if ((pci->bar[0] & 1U) == 0U) {
        return false;
    }

    uint16_t io_base = (uint16_t)(pci->bar[0] & ~3U);
    if (io_base == 0U) {
        return false;
    }

    pci_enable_bus_mastering(pci);

    /* 1. Reset and acknowledge device. */
    outb((uint16_t)(io_base + VIRTIO_REG_STATUS), 0U);
    outb((uint16_t)(io_base + VIRTIO_REG_STATUS), VIRTIO_STATUS_ACK);
    outb((uint16_t)(io_base + VIRTIO_REG_STATUS),
         (uint8_t)(VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER));

    /* 2. Negotiate only MAC + STATUS (keep legacy 10-byte virtio_net_hdr). */
    uint32_t dev_features = inl((uint16_t)(io_base + VIRTIO_REG_DEV_FEAT));
    uint32_t guest_features = dev_features & (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    outl((uint16_t)(io_base + VIRTIO_REG_GUEST_FEAT), guest_features);

    memset(&eth0_state, 0, sizeof(eth0_state));
    spinlock_init(&eth0_state.rx_lock);
    spinlock_init(&eth0_state.tx_lock);
    eth0_state.io_base = io_base;
    eth0_state.has_status_feat = (guest_features & VIRTIO_NET_F_STATUS) != 0U;

    /* 3. Set up RX queue (0) and TX queue (1). */
    if (!setup_vring(io_base, VNET_QUEUE_RX, &eth0_state.rxq)) {
        return false;
    }
    if (!setup_vring(io_base, VNET_QUEUE_TX, &eth0_state.txq)) {
        pmm_free_contiguous(eth0_state.rxq.mem, eth0_state.rxq.pages);
        return false;
    }

    eth0_state.rx_count = (eth0_state.rxq.qsize < VNET_RX_SLOTS) ? eth0_state.rxq.qsize : VNET_RX_SLOTS;
    eth0_state.tx_count = (eth0_state.txq.qsize < VNET_TX_SLOTS) ? eth0_state.txq.qsize : VNET_TX_SLOTS;

    eth0_state.rx_buf_pages = ((size_t)eth0_state.rx_count * VNET_SLOT_STRIDE + PMM_PAGE_SIZE - 1U) / PMM_PAGE_SIZE;
    eth0_state.tx_buf_pages = ((size_t)eth0_state.tx_count * VNET_SLOT_STRIDE + PMM_PAGE_SIZE - 1U) / PMM_PAGE_SIZE;

    eth0_state.rx_bufs = (uint8_t *)pmm_alloc_contiguous_low32(eth0_state.rx_buf_pages);
    eth0_state.tx_bufs = (uint8_t *)pmm_alloc_contiguous_low32(eth0_state.tx_buf_pages);
    if (eth0_state.rx_bufs == NULL || eth0_state.tx_bufs == NULL) {
        if (eth0_state.rx_bufs != NULL) { pmm_free_contiguous(eth0_state.rx_bufs, eth0_state.rx_buf_pages); }
        if (eth0_state.tx_bufs != NULL) { pmm_free_contiguous(eth0_state.tx_bufs, eth0_state.tx_buf_pages); }
        pmm_free_contiguous(eth0_state.txq.mem, eth0_state.txq.pages);
        pmm_free_contiguous(eth0_state.rxq.mem, eth0_state.rxq.pages);
        return false;
    }
    memset(eth0_state.rx_bufs, 0, eth0_state.rx_buf_pages * PMM_PAGE_SIZE);
    memset(eth0_state.tx_bufs, 0, eth0_state.tx_buf_pages * PMM_PAGE_SIZE);

    eth0_state.rx_bufs_phys = pmm_virt_to_phys(eth0_state.rx_bufs);
    eth0_state.tx_bufs_phys = pmm_virt_to_phys(eth0_state.tx_bufs);

    /* 4. Pre-populate RX ring descriptors. */
    for (uint16_t i = 0; i < eth0_state.rx_count; i++) {
        eth0_state.rxq.desc[i].addr = eth0_state.rx_bufs_phys + (uint64_t)i * VNET_SLOT_STRIDE;
        eth0_state.rxq.desc[i].len = VNET_SLOT_STRIDE;
        eth0_state.rxq.desc[i].flags = VRING_DESC_F_WRITE;
        eth0_state.rxq.desc[i].next = 0U;
        eth0_state.rxq.avail->ring[i] = i;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    eth0_state.rxq.avail->idx = eth0_state.rx_count;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    /* 5. Read MAC address & link status from device config space. */
    if ((guest_features & VIRTIO_NET_F_MAC) != 0U) {
        for (uint16_t i = 0; i < 6U; i++) {
            eth0_state.dev.mac[i] = inb((uint16_t)(io_base + VIRTIO_REG_NET_MAC + i));
        }
    } else {
        static const uint8_t fallback_mac[6] = { 0x52U, 0x54U, 0x00U, 0xEAU, 0x61U, 0xE0U };
        memcpy(eth0_state.dev.mac, fallback_mac, 6U);
    }

    bool link_up = true;
    if (eth0_state.has_status_feat) {
        uint16_t st = inw((uint16_t)(io_base + VIRTIO_REG_NET_STATUS));
        link_up = (st & VIRTIO_NET_S_LINK_UP) != 0U;
    }

    /* 6. Mark DRIVER_OK and notify RX queue so device begins filling descriptors. */
    outb((uint16_t)(io_base + VIRTIO_REG_STATUS),
         (uint8_t)(VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_DRIVER_OK));
    outw((uint16_t)(io_base + VIRTIO_REG_QUEUE_NOT), VNET_QUEUE_RX);

    /* 7. Register eth0 with default QEMU user-mode SLIRP IPv4 config (DHCP replaces in 10.2). */
    strlcpy(eth0_state.dev.name, "eth0", sizeof(eth0_state.dev.name));
    eth0_state.dev.mtu = NET_ETH_MTU;
    eth0_state.dev.up = true;
    eth0_state.dev.link_up = link_up;
    eth0_state.dev.ip_addr = IPV4_ADDR(10, 0, 2, 15);
    eth0_state.dev.netmask = IPV4_ADDR(255, 255, 255, 0);
    eth0_state.dev.gateway = IPV4_ADDR(10, 0, 2, 2);
    eth0_state.dev.ops = &virtio_net_ops;
    eth0_state.dev.driver_data = &eth0_state;

    eth0_online = netdev_register(&eth0_state.dev);
    return eth0_online;
}
