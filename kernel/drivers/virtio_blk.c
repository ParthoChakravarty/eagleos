#include <eagleos/virtio_blk.h>
#include <eagleos/blkdev.h>
#include <eagleos/errno.h>
#include <eagleos/pci.h>
#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

#define VIRTIO_PCI_VENDOR     0x1AF4U
#define VIRTIO_PCI_DEV_BLK    0x1001U /* Legacy / Transitional virtio-blk */

/* Legacy VirtIO PCI I/O register offsets */
#define VIRTIO_REG_DEV_FEAT   0x00U
#define VIRTIO_REG_GUEST_FEAT 0x04U
#define VIRTIO_REG_QUEUE_ADDR 0x08U
#define VIRTIO_REG_QUEUE_SIZE 0x0CU
#define VIRTIO_REG_QUEUE_SEL  0x0EU
#define VIRTIO_REG_QUEUE_NOT  0x10U
#define VIRTIO_REG_STATUS     0x12U
#define VIRTIO_REG_ISR        0x13U
#define VIRTIO_REG_BLK_CAP    0x14U

#define VIRTIO_STATUS_ACK       0x01U
#define VIRTIO_STATUS_DRIVER    0x02U
#define VIRTIO_STATUS_DRIVER_OK 0x04U
#define VIRTIO_BLK_F_RO         (1U << 5)

#define VRING_DESC_F_NEXT       1U
#define VRING_DESC_F_WRITE      2U

#define VIRTIO_BLK_T_IN         0U
#define VIRTIO_BLK_T_OUT        1U

#define VIRTIO_DMA_MAX_SECTORS  8U /* 4 KiB bounce buffer */
#define VIRTIO_POLL_TIMEOUT     50000000U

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

struct virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

struct virtio_blk_state {
    uint16_t io_base;
    uint16_t queue_size;
    uint16_t last_used_idx;
    struct vring_desc *desc;
    struct vring_avail *avail;
    volatile struct vring_used *used;
    struct virtio_blk_req_hdr *req_hdr;
    volatile uint8_t *req_status;
    uint8_t *bounce_buf;
    uint64_t req_hdr_phys;
    uint64_t req_status_phys;
    uint64_t bounce_phys;
    spinlock_t lock;
    struct blkdev dev;
};

static struct virtio_blk_state vda_state;
static bool vda_online = false;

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

static int virtio_blk_io_chunk(
    struct virtio_blk_state *st,
    uint64_t lba,
    size_t sectors,
    void *buf,
    bool is_write
)
{
    size_t bytes = sectors * BLKDEV_SECTOR_SIZE;
    if (is_write) {
        memcpy(st->bounce_buf, buf, bytes);
    }

    st->req_hdr->type = is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    st->req_hdr->reserved = 0U;
    st->req_hdr->sector = lba;
    *(st->req_status) = 0xFFU;

    /* 3-descriptor chain: [0]=header, [1]=data bounce buffer, [2]=status byte */
    st->desc[0].addr = st->req_hdr_phys;
    st->desc[0].len = (uint32_t)sizeof(struct virtio_blk_req_hdr);
    st->desc[0].flags = VRING_DESC_F_NEXT;
    st->desc[0].next = 1U;

    st->desc[1].addr = st->bounce_phys;
    st->desc[1].len = (uint32_t)bytes;
    st->desc[1].flags = (uint16_t)(VRING_DESC_F_NEXT | (is_write ? 0U : VRING_DESC_F_WRITE));
    st->desc[1].next = 2U;

    st->desc[2].addr = st->req_status_phys;
    st->desc[2].len = 1U;
    st->desc[2].flags = VRING_DESC_F_WRITE;
    st->desc[2].next = 0U;

    uint16_t avail_slot = (uint16_t)(st->avail->idx % st->queue_size);
    st->avail->ring[avail_slot] = 0U;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    st->avail->idx++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    outw((uint16_t)(st->io_base + VIRTIO_REG_QUEUE_NOT), 0U);

    uint16_t expected_used = (uint16_t)(st->last_used_idx + 1U);
    uint32_t spins = 0;
    while (st->used->idx != expected_used) {
        if (++spins >= VIRTIO_POLL_TIMEOUT) {
            return -EIO;
        }
        __asm__ volatile ("pause" ::: "memory");
    }

    st->last_used_idx = expected_used;
    (void)inb((uint16_t)(st->io_base + VIRTIO_REG_ISR));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    if (*(st->req_status) != 0U) {
        return -EIO;
    }

    if (!is_write) {
        memcpy(buf, st->bounce_buf, bytes);
    }
    return 0;
}

static int virtio_blk_transfer(struct blkdev *dev, uint64_t lba, size_t count,
                               void *buf, bool is_write)
{
    struct virtio_blk_state *st = (struct virtio_blk_state *)dev->driver_data;
    if (st == NULL) { return -ENODEV; }

    uint8_t *ptr = (uint8_t *)buf;
    size_t remaining = count;
    uint64_t cur_lba = lba;

    uint64_t irq = spinlock_irq_save(&st->lock);
    while (remaining > 0U) {
        size_t chunk = (remaining > VIRTIO_DMA_MAX_SECTORS) ? VIRTIO_DMA_MAX_SECTORS : remaining;
        int rc = virtio_blk_io_chunk(st, cur_lba, chunk, ptr, is_write);
        if (rc < 0) {
            spinlock_irq_restore(&st->lock, irq);
            return rc;
        }
        cur_lba += (uint64_t)chunk;
        ptr += chunk * BLKDEV_SECTOR_SIZE;
        remaining -= chunk;
    }
    spinlock_irq_restore(&st->lock, irq);
    return 0;
}

static int virtio_blk_read(struct blkdev *dev, uint64_t lba, size_t count, void *buf)
{
    return virtio_blk_transfer(dev, lba, count, buf, false);
}

static int virtio_blk_write(struct blkdev *dev, uint64_t lba, size_t count, const void *buf)
{
    return virtio_blk_transfer(dev, lba, count, (void *)(uintptr_t)buf, true);
}

static const struct blkdev_ops virtio_blk_ops = {
    .read_sectors = virtio_blk_read,
    .write_sectors = virtio_blk_write
};

bool virtio_blk_init(void)
{
    vda_online = false;
    const struct pci_device *pci = pci_find_device(VIRTIO_PCI_VENDOR, VIRTIO_PCI_DEV_BLK);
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

    /* 1. Reset device. */
    outb((uint16_t)(io_base + VIRTIO_REG_STATUS), 0U);
    outb((uint16_t)(io_base + VIRTIO_REG_STATUS), VIRTIO_STATUS_ACK);
    outb((uint16_t)(io_base + VIRTIO_REG_STATUS), (uint8_t)(VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER));

    /* 2. Feature negotiation (accept baseline 3-descriptor layout). */
    uint32_t dev_features = inl((uint16_t)(io_base + VIRTIO_REG_DEV_FEAT));
    bool read_only = (dev_features & VIRTIO_BLK_F_RO) != 0U;
    outl((uint16_t)(io_base + VIRTIO_REG_GUEST_FEAT), 0U);

    /* 3. Configure Virtqueue 0. */
    outw((uint16_t)(io_base + VIRTIO_REG_QUEUE_SEL), 0U);
    uint16_t qsize = inw((uint16_t)(io_base + VIRTIO_REG_QUEUE_SIZE));
    if (qsize < 4U || qsize > 1024U) {
        return false;
    }

    size_t desc_bytes = (size_t)qsize * sizeof(struct vring_desc);
    size_t avail_bytes = 6U + (size_t)qsize * sizeof(uint16_t);
    size_t used_offset = align_page(desc_bytes + avail_bytes);
    size_t used_bytes = align_page(6U + (size_t)qsize * sizeof(struct vring_used_elem));
    size_t vq_pages = (used_offset + used_bytes) / PMM_PAGE_SIZE;

    uint8_t *vq_mem = (uint8_t *)pmm_alloc_contiguous_low32(vq_pages);
    if (vq_mem == NULL) {
        return false;
    }

    /* Allocate 2 low-32 DMA pages: page 0 = req header + status, page 1 = 4 KiB bounce buffer. */
    uint8_t *dma_mem = (uint8_t *)pmm_alloc_contiguous_low32(2U);
    if (dma_mem == NULL) {
        pmm_free_contiguous(vq_mem, vq_pages);
        return false;
    }

    uint64_t vq_phys = pmm_virt_to_phys(vq_mem);
    uint64_t dma_phys = pmm_virt_to_phys(dma_mem);

    memset(&vda_state, 0, sizeof(vda_state));
    spinlock_init(&vda_state.lock);
    vda_state.io_base = io_base;
    vda_state.queue_size = qsize;
    vda_state.last_used_idx = 0U;
    vda_state.desc = (struct vring_desc *)vq_mem;
    vda_state.avail = (struct vring_avail *)(vq_mem + desc_bytes);
    vda_state.used = (volatile struct vring_used *)(vq_mem + used_offset);
    vda_state.avail->flags = 1U; /* VRING_AVAIL_F_NO_INTERRUPT (polling mode) */

    vda_state.req_hdr = (struct virtio_blk_req_hdr *)dma_mem;
    vda_state.req_status = (volatile uint8_t *)(dma_mem + 64U);
    vda_state.bounce_buf = dma_mem + PMM_PAGE_SIZE;
    vda_state.req_hdr_phys = dma_phys;
    vda_state.req_status_phys = dma_phys + 64U;
    vda_state.bounce_phys = dma_phys + PMM_PAGE_SIZE;

    outl((uint16_t)(io_base + VIRTIO_REG_QUEUE_ADDR), (uint32_t)(vq_phys >> 12));

    /* 4. Read capacity (sectors) and mark DRIVER_OK. */
    uint64_t cap_lo = (uint64_t)inl((uint16_t)(io_base + VIRTIO_REG_BLK_CAP));
    uint64_t cap_hi = (uint64_t)inl((uint16_t)(io_base + VIRTIO_REG_BLK_CAP + 4U));
    uint64_t sectors = cap_lo | (cap_hi << 32);

    outb((uint16_t)(io_base + VIRTIO_REG_STATUS),
         (uint8_t)(VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_DRIVER_OK));

    if (sectors == 0ULL) {
        pmm_free_contiguous(dma_mem, 2U);
        pmm_free_contiguous(vq_mem, vq_pages);
        return false;
    }

    strlcpy(vda_state.dev.name, "vda", sizeof(vda_state.dev.name));
    vda_state.dev.sector_count = sectors;
    vda_state.dev.sector_size = BLKDEV_SECTOR_SIZE;
    vda_state.dev.read_only = read_only;
    vda_state.dev.ops = &virtio_blk_ops;
    vda_state.dev.driver_data = &vda_state;

    vda_online = blkdev_register(&vda_state.dev);
    return vda_online;
}
