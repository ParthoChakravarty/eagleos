/*
 * EagleOS v0.22.0 — PCIe NVMe 1.x / 2.0 Storage Controller & Namespace Driver
 * Enumerates PCI class 01:08:02 controllers, initializes Admin & I/O SQ/CQ pairs,
 * identifies active namespaces (512 B and 4096 B native LBAs), and registers
 * /dev/nvme<ctrl>n<nsid> block devices with blkdev.
 *
 * Bare-metal safety: only probes and registers blkdev/partitions; never auto-mounts
 * non-EagleOS host partitions.
 */
#include <eagleos/nvme.h>
#include <eagleos/blkdev.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/pci.h>
#include <eagleos/pmm.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PCI_CLASS_MASS_STORAGE 0x01U
#define PCI_SUBCLASS_NVME      0x08U
#define PCI_PROGIF_NVME        0x02U

/* NVMe Controller MMIO Register Offsets (BAR0) */
#define NVME_REG_CAP           0x0000U
#define NVME_REG_VS            0x0008U
#define NVME_REG_INTMS         0x000CU
#define NVME_REG_INTMC         0x0010U
#define NVME_REG_CC            0x0014U
#define NVME_REG_CSTS          0x001CU
#define NVME_REG_AQA           0x0024U
#define NVME_REG_ASQ           0x0028U
#define NVME_REG_ACQ           0x0030U
#define NVME_REG_DBS           0x1000U

#define NVME_CC_EN             (1U << 0)
#define NVME_CC_CSS_NVM        (0U << 4)
#define NVME_CC_MPS_4K         (0U << 7)
#define NVME_CC_AMS_RR         (0U << 11)
#define NVME_CC_IOSQES_64      (6U << 16)
#define NVME_CC_IOCQES_16      (4U << 20)

#define NVME_CSTS_RDY          (1U << 0)
#define NVME_CSTS_CFS          (1U << 1)

/* Admin Opcodes */
#define NVME_ADMIN_CREATE_IOSQ 0x01U
#define NVME_ADMIN_CREATE_IOCQ 0x05U
#define NVME_ADMIN_IDENTIFY    0x06U

/* NVM I/O Opcodes */
#define NVME_NVM_WRITE         0x01U
#define NVME_NVM_READ          0x02U

#define NVME_ADMIN_QDEPTH      32U
#define NVME_IO_QDEPTH_MAX     64U
#define NVME_POLL_ITERS        50000000U

struct nvme_sqe {
    uint8_t  opc;
    uint8_t  flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsvd2;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} __attribute__((packed));

struct nvme_cqe {
    uint32_t result;
    uint32_t rsvd;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status; /* bit 0: phase tag, bits 1..15: status field */
} __attribute__((packed));

_Static_assert(sizeof(struct nvme_sqe) == 64U, "NVMe SQE must be 64 bytes");
_Static_assert(sizeof(struct nvme_cqe) == 16U, "NVMe CQE must be 16 bytes");

struct nvme_queue {
    struct nvme_sqe *sq;
    struct nvme_cqe *cq;
    uint64_t sq_phys;
    uint64_t cq_phys;
    uint16_t depth;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint16_t next_cid;
    uint8_t  cq_phase;
    uint16_t qid;
};

struct nvme_controller;

struct nvme_namespace {
    struct nvme_controller *ctrl;
    uint32_t nsid;
    uint64_t lba_count;    /* Native blocks */
    uint32_t lba_size;     /* 512 or 4096 bytes */
    struct blkdev bdev;
};

struct nvme_controller {
    bool active;
    uint8_t ctrl_idx;
    struct pci_device pci;
    volatile uint8_t *mmio;
    uint32_t dstrd_bytes;
    uint32_t version;
    uint16_t mqes;
    volatile uint32_t io_busy;

    struct nvme_queue admin_q;
    struct nvme_queue io_q;

    uint8_t *dma_page;
    uint64_t dma_page_phys;

    char model[44];
    char serial[24];
    uint32_t ns_count;
    struct nvme_namespace namespaces[NVME_MAX_NAMESPACES];
};

static struct nvme_controller nvme_ctrls[NVME_MAX_CONTROLLERS];
static size_t nvme_ctrl_count = 0U;

static void nvme_log(const char *s)
{
    console_write(s);
}

static void nvme_log_u64(uint64_t v)
{
    char buf[24];
    size_t n = 0U;
    if (v == 0ULL) { buf[n++] = '0'; }
    else {
        while (v > 0ULL && n < sizeof(buf) - 1U) {
            buf[n++] = (char)('0' + (v % 10ULL));
            v /= 10ULL;
        }
    }
    char out[24];
    for (size_t i = 0U; i < n; i++) { out[i] = buf[n - 1U - i]; }
    out[n] = '\0';
    nvme_log(out);
}

static void nvme_log_hex32(uint32_t v)
{
    static const char hx[] = "0123456789abcdef";
    char out[11];
    out[0] = '0'; out[1] = 'x';
    for (int i = 0; i < 8; i++) {
        out[2 + i] = hx[(v >> ((7 - i) * 4)) & 0xFU];
    }
    out[10] = '\0';
    nvme_log(out);
}

static inline uint32_t mmio_read32(volatile uint8_t *base, uint32_t off)
{
    return *(volatile const uint32_t *)(base + off);
}

static inline void mmio_write32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(base + off) = val;
}

static inline uint64_t mmio_read64(volatile uint8_t *base, uint32_t off)
{
    uint32_t lo = mmio_read32(base, off);
    uint32_t hi = mmio_read32(base, off + 4U);
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

static inline void mmio_write64(volatile uint8_t *base, uint32_t off, uint64_t val)
{
    mmio_write32(base, off, (uint32_t)(val & 0xFFFFFFFFULL));
    mmio_write32(base, off + 4U, (uint32_t)(val >> 32));
}

static void nvme_lock(struct nvme_controller *c)
{
    while (__atomic_exchange_n(&c->io_busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
}

static void nvme_unlock(struct nvme_controller *c)
{
    __atomic_store_n(&c->io_busy, 0U, __ATOMIC_RELEASE);
}

static void nvme_ring_sq_doorbell(struct nvme_controller *c, const struct nvme_queue *q)
{
    uint32_t off = NVME_REG_DBS + (uint32_t)(2U * q->qid) * c->dstrd_bytes;
    __asm__ volatile ("mfence" ::: "memory");
    mmio_write32(c->mmio, off, (uint32_t)q->sq_tail);
}

static void nvme_ring_cq_doorbell(struct nvme_controller *c, const struct nvme_queue *q)
{
    uint32_t off = NVME_REG_DBS + (uint32_t)(2U * q->qid + 1U) * c->dstrd_bytes;
    __asm__ volatile ("mfence" ::: "memory");
    mmio_write32(c->mmio, off, (uint32_t)q->cq_head);
}

static bool nvme_wait_ready(struct nvme_controller *c, bool want_ready)
{
    for (uint32_t i = 0U; i < NVME_POLL_ITERS; i++) {
        uint32_t csts = mmio_read32(c->mmio, NVME_REG_CSTS);
        if ((csts & NVME_CSTS_CFS) != 0U) {
            return false;
        }
        bool rdy = (csts & NVME_CSTS_RDY) != 0U;
        if (rdy == want_ready) {
            return true;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    return false;
}

static int nvme_submit_sync_locked(struct nvme_controller *c, struct nvme_queue *q,
                                   struct nvme_sqe *cmd, uint32_t *result_out)
{
    uint16_t cid = ++q->next_cid;
    if (cid == 0U) { cid = ++q->next_cid; }
    cmd->cid = cid;

    uint16_t slot = q->sq_tail;
    q->sq[slot] = *cmd;
    q->sq_tail = (uint16_t)((slot + 1U) % q->depth);
    nvme_ring_sq_doorbell(c, q);

    for (uint32_t i = 0U; i < NVME_POLL_ITERS; i++) {
        volatile const struct nvme_cqe *cqe = &q->cq[q->cq_head];
        uint16_t st = cqe->status;
        if ((uint8_t)(st & 1U) == q->cq_phase) {
            uint16_t got_cid = cqe->cid;
            uint32_t res = cqe->result;
            uint16_t sc = (uint16_t)(st >> 1);

            q->cq_head++;
            if (q->cq_head >= q->depth) {
                q->cq_head = 0U;
                q->cq_phase ^= 1U;
            }
            nvme_ring_cq_doorbell(c, q);

            if (got_cid != cid) {
                continue;
            }
            if (result_out != NULL) { *result_out = res; }
            return (sc == 0U) ? 0 : -EIO;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    return -EIO;
}

static bool nvme_alloc_queue(struct nvme_queue *q, uint16_t qid, uint16_t depth)
{
    memset(q, 0, sizeof(*q));
    void *sq_p = pmm_alloc_page();
    void *cq_p = pmm_alloc_page();
    if (sq_p == NULL || cq_p == NULL) {
        if (sq_p != NULL) { (void)pmm_free_page(sq_p); }
        if (cq_p != NULL) { (void)pmm_free_page(cq_p); }
        return false;
    }
    q->sq       = (struct nvme_sqe *)sq_p;
    q->cq       = (struct nvme_cqe *)cq_p;
    q->sq_phys  = pmm_virt_to_phys(sq_p);
    q->cq_phys  = pmm_virt_to_phys(cq_p);
    q->depth    = depth;
    q->cq_phase = 1U;
    q->qid      = qid;
    return true;
}

static void trim_nvme_str(const uint8_t *src, size_t len, char *dst, size_t dst_cap)
{
    size_t n = (len < dst_cap - 1U) ? len : (dst_cap - 1U);
    while (n > 0U && (src[n - 1U] == ' ' || src[n - 1U] == '\0')) {
        n--;
    }
    for (size_t i = 0U; i < n; i++) {
        uint8_t ch = src[i];
        dst[i] = (ch >= 0x20U && ch <= 0x7EU) ? (char)ch : ' ';
    }
    dst[n] = '\0';
}

/* Transfer 1..N native blocks (up to 4 KiB total) using controller's DMA bounce page. */
static int nvme_rw_native_locked(struct nvme_namespace *ns, uint64_t nlba,
                                 uint32_t nblocks, bool is_write)
{
    struct nvme_controller *c = ns->ctrl;
    struct nvme_sqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc   = is_write ? NVME_NVM_WRITE : NVME_NVM_READ;
    cmd.nsid  = ns->nsid;
    cmd.prp1  = c->dma_page_phys;
    cmd.cdw10 = (uint32_t)(nlba & 0xFFFFFFFFULL);
    cmd.cdw11 = (uint32_t)(nlba >> 32);
    cmd.cdw12 = nblocks - 1U; /* 0-based NLB count */
    return nvme_submit_sync_locked(c, &c->io_q, &cmd, NULL);
}

static int nvme_read_sectors(struct blkdev *dev, uint64_t lba, size_t count, void *buf)
{
    if (dev == NULL || dev->driver_data == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }
    if (lba > dev->sector_count || count > (size_t)(dev->sector_count - lba)) {
        return -EINVAL;
    }

    struct nvme_namespace *ns = (struct nvme_namespace *)dev->driver_data;
    struct nvme_controller *c = ns->ctrl;
    uint8_t *dst = (uint8_t *)buf;

    nvme_lock(c);
    int rc = 0;

    if (ns->lba_size == 512U) {
        size_t done = 0U;
        while (done < count) {
            uint32_t chunk = (uint32_t)((count - done > 8U) ? 8U : (count - done));
            rc = nvme_rw_native_locked(ns, lba + done, chunk, false);
            if (rc != 0) { break; }
            memcpy(dst + done * 512U, c->dma_page, (size_t)chunk * 512U);
            done += chunk;
        }
    } else if (ns->lba_size == 4096U) {
        size_t done = 0U;
        while (done < count) {
            uint64_t cur_sec = lba + done;
            uint64_t nlba = cur_sec / 8ULL;
            size_t sub_off = (size_t)(cur_sec % 8ULL);
            size_t take = 8U - sub_off;
            if (take > count - done) { take = count - done; }
            rc = nvme_rw_native_locked(ns, nlba, 1U, false);
            if (rc != 0) { break; }
            memcpy(dst + done * 512U, c->dma_page + sub_off * 512U, take * 512U);
            done += take;
        }
    } else {
        rc = -ENODEV;
    }

    nvme_unlock(c);
    return rc;
}

static int nvme_write_sectors(struct blkdev *dev, uint64_t lba, size_t count, const void *buf)
{
    if (dev == NULL || dev->driver_data == NULL || buf == NULL) { return -EINVAL; }
    if (dev->read_only) { return -EROFS; }
    if (count == 0U) { return 0; }
    if (lba > dev->sector_count || count > (size_t)(dev->sector_count - lba)) {
        return -EINVAL;
    }

    struct nvme_namespace *ns = (struct nvme_namespace *)dev->driver_data;
    struct nvme_controller *c = ns->ctrl;
    const uint8_t *src = (const uint8_t *)buf;

    nvme_lock(c);
    int rc = 0;

    if (ns->lba_size == 512U) {
        size_t done = 0U;
        while (done < count) {
            uint32_t chunk = (uint32_t)((count - done > 8U) ? 8U : (count - done));
            memcpy(c->dma_page, src + done * 512U, (size_t)chunk * 512U);
            rc = nvme_rw_native_locked(ns, lba + done, chunk, true);
            if (rc != 0) { break; }
            done += chunk;
        }
    } else if (ns->lba_size == 4096U) {
        size_t done = 0U;
        while (done < count) {
            uint64_t cur_sec = lba + done;
            uint64_t nlba = cur_sec / 8ULL;
            size_t sub_off = (size_t)(cur_sec % 8ULL);
            size_t take = 8U - sub_off;
            if (take > count - done) { take = count - done; }
            if (sub_off != 0U || take < 8U) {
                rc = nvme_rw_native_locked(ns, nlba, 1U, false);
                if (rc != 0) { break; }
            }
            memcpy(c->dma_page + sub_off * 512U, src + done * 512U, take * 512U);
            rc = nvme_rw_native_locked(ns, nlba, 1U, true);
            if (rc != 0) { break; }
            done += take;
        }
    } else {
        rc = -ENODEV;
    }

    nvme_unlock(c);
    return rc;
}

static const struct blkdev_ops nvme_blkdev_ops = {
    .read_sectors  = nvme_read_sectors,
    .write_sectors = nvme_write_sectors
};

static void format_ns_name(uint8_t ctrl_idx, uint32_t nsid, char out[BLKDEV_NAME_MAX])
{
    size_t p = 0U;
    const char *pfx = "nvme";
    while (pfx[p] != '\0') { out[p] = pfx[p]; p++; }
    out[p++] = (char)('0' + (ctrl_idx % 10U));
    out[p++] = 'n';
    if (nsid >= 10U && p + 2U < BLKDEV_NAME_MAX) {
        out[p++] = (char)('0' + ((nsid / 10U) % 10U));
    }
    out[p++] = (char)('0' + (nsid % 10U));
    out[p] = '\0';
}

static bool nvme_probe_namespace(struct nvme_controller *c, uint32_t nsid, bool verbose)
{
    if (c->ns_count >= NVME_MAX_NAMESPACES || nsid == 0U) { return false; }

    memset(c->dma_page, 0, VMM_PAGE_SIZE);
    struct nvme_sqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc   = NVME_ADMIN_IDENTIFY;
    cmd.nsid  = nsid;
    cmd.prp1  = c->dma_page_phys;
    cmd.cdw10 = 0x00U; /* CNS = 0x00: Identify Namespace */

    if (nvme_submit_sync_locked(c, &c->admin_q, &cmd, NULL) != 0) {
        return false;
    }

    uint64_t nsze = 0ULL;
    memcpy(&nsze, c->dma_page + 0U, sizeof(nsze));
    if (nsze == 0ULL) {
        return false;
    }

    uint8_t flbas = c->dma_page[26];
    uint8_t fmt_idx = (uint8_t)(flbas & 0x0FU);
    uint32_t lbaf = 0U;
    memcpy(&lbaf, c->dma_page + 128U + (size_t)fmt_idx * 4U, sizeof(lbaf));
    uint8_t lbads = (uint8_t)((lbaf >> 16) & 0xFFU);
    uint32_t lba_size = (lbads >= 9U && lbads <= 12U) ? (1U << lbads) : 512U;
    if (lba_size != 512U && lba_size != 4096U) {
        return false;
    }

    uint64_t sectors_512 = nsze * (uint64_t)(lba_size / 512U);
    struct nvme_namespace *ns = &c->namespaces[c->ns_count];
    memset(ns, 0, sizeof(*ns));
    ns->ctrl      = c;
    ns->nsid      = nsid;
    ns->lba_count = nsze;
    ns->lba_size  = lba_size;

    format_ns_name(c->ctrl_idx, nsid, ns->bdev.name);
    ns->bdev.sector_count = sectors_512;
    ns->bdev.sector_size  = BLKDEV_SECTOR_SIZE;
    ns->bdev.read_only    = false;
    ns->bdev.ops          = &nvme_blkdev_ops;
    ns->bdev.driver_data  = ns;

    if (!blkdev_register(&ns->bdev)) {
        return false;
    }

    c->ns_count++;
    if (verbose) {
        nvme_log("  [nvme] Registered /dev/");
        nvme_log(ns->bdev.name);
        nvme_log(" (");
        nvme_log_u64((sectors_512 * 512ULL) / (1024ULL * 1024ULL));
        nvme_log(" MiB, LBA=");
        nvme_log_u64(lba_size);
        nvme_log("B)\n");
    }
    return true;
}

static bool nvme_init_controller(const struct pci_device *dev, bool verbose)
{
    if (nvme_ctrl_count >= NVME_MAX_CONTROLLERS) { return false; }

    /* BAR0 is 64-bit MMIO on NVMe controllers */
    uint32_t bar0 = dev->bar[0];
    if ((bar0 & 1U) != 0U) { return false; }
    uint64_t bar_phys = (uint64_t)(bar0 & ~0xFU);
    if ((bar0 & 0x6U) == 0x4U) {
        bar_phys |= ((uint64_t)dev->bar[1] << 32);
    }
    if (bar_phys == 0ULL) { return false; }

    pci_enable_bus_mastering(dev);
    volatile uint8_t *mmio = (volatile uint8_t *)vmm_map_mmio(bar_phys, 16384U);
    if (mmio == NULL) { return false; }

    uint64_t cap = mmio_read64(mmio, NVME_REG_CAP);
    uint32_t vs  = mmio_read32(mmio, NVME_REG_VS);
    uint16_t mqes = (uint16_t)((cap & 0xFFFFULL) + 1ULL);
    uint32_t dstrd = (uint32_t)((cap >> 32) & 0xFULL);
    uint32_t mpsmin = (uint32_t)((cap >> 48) & 0xFULL);
    if (mpsmin > 0U || mqes < 2U) {
        return false;
    }

    struct nvme_controller *c = &nvme_ctrls[nvme_ctrl_count];
    memset(c, 0, sizeof(*c));
    c->ctrl_idx    = (uint8_t)nvme_ctrl_count;
    c->pci         = *dev;
    c->mmio        = mmio;
    c->dstrd_bytes = 4U << dstrd;
    c->version     = vs;
    c->mqes        = mqes;

    /* 1. Disable controller and wait for CSTS.RDY == 0 */
    uint32_t cc = mmio_read32(mmio, NVME_REG_CC);
    if ((cc & NVME_CC_EN) != 0U) {
        mmio_write32(mmio, NVME_REG_CC, cc & ~NVME_CC_EN);
        if (!nvme_wait_ready(c, false)) { return false; }
    }

    /* Mask legacy/MSI interrupts (we poll synchronously) */
    mmio_write32(mmio, NVME_REG_INTMS, 0xFFFFFFFFU);

    /* 2. Allocate Admin Queue, I/O Queue, and 4 KiB DMA bounce page */
    uint16_t admin_depth = (mqes < NVME_ADMIN_QDEPTH) ? mqes : NVME_ADMIN_QDEPTH;
    uint16_t io_depth    = (mqes < NVME_IO_QDEPTH_MAX) ? mqes : NVME_IO_QDEPTH_MAX;
    if (!nvme_alloc_queue(&c->admin_q, 0U, admin_depth)) { return false; }
    if (!nvme_alloc_queue(&c->io_q, 1U, io_depth)) { return false; }
    c->dma_page = (uint8_t *)pmm_alloc_page();
    if (c->dma_page == NULL) { return false; }
    c->dma_page_phys = pmm_virt_to_phys(c->dma_page);

    /* 3. Program AQA, ASQ, ACQ, then enable CC.EN */
    uint32_t aqa = ((uint32_t)(admin_depth - 1U) << 16) | (uint32_t)(admin_depth - 1U);
    mmio_write32(mmio, NVME_REG_AQA, aqa);
    mmio_write64(mmio, NVME_REG_ASQ, c->admin_q.sq_phys);
    mmio_write64(mmio, NVME_REG_ACQ, c->admin_q.cq_phys);

    uint32_t new_cc = NVME_CC_EN | NVME_CC_CSS_NVM | NVME_CC_MPS_4K |
                      NVME_CC_AMS_RR | NVME_CC_IOSQES_64 | NVME_CC_IOCQES_16;
    mmio_write32(mmio, NVME_REG_CC, new_cc);
    if (!nvme_wait_ready(c, true)) { return false; }

    /* 4. Identify Controller (CNS = 0x01) */
    memset(c->dma_page, 0, VMM_PAGE_SIZE);
    struct nvme_sqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc   = NVME_ADMIN_IDENTIFY;
    cmd.prp1  = c->dma_page_phys;
    cmd.cdw10 = 0x01U;
    if (nvme_submit_sync_locked(c, &c->admin_q, &cmd, NULL) != 0) {
        return false;
    }

    trim_nvme_str(c->dma_page + 4U, 20U, c->serial, sizeof(c->serial));
    trim_nvme_str(c->dma_page + 24U, 40U, c->model, sizeof(c->model));
    uint32_t nn = 0U;
    memcpy(&nn, c->dma_page + 516U, sizeof(nn));
    if (nn == 0U) { nn = 1U; }
    if (nn > 16U) { nn = 16U; }

    /* 5. Create I/O Completion Queue (QID=1) and I/O Submission Queue (QID=1) */
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc   = NVME_ADMIN_CREATE_IOCQ;
    cmd.prp1  = c->io_q.cq_phys;
    cmd.cdw10 = ((uint32_t)(io_depth - 1U) << 16) | 1U;
    cmd.cdw11 = 1U; /* PC = 1 (physically contiguous), IEN = 0 */
    if (nvme_submit_sync_locked(c, &c->admin_q, &cmd, NULL) != 0) {
        return false;
    }

    memset(&cmd, 0, sizeof(cmd));
    cmd.opc   = NVME_ADMIN_CREATE_IOSQ;
    cmd.prp1  = c->io_q.sq_phys;
    cmd.cdw10 = ((uint32_t)(io_depth - 1U) << 16) | 1U;
    cmd.cdw11 = (1U << 16) | 1U; /* CQID = 1, PC = 1 */
    if (nvme_submit_sync_locked(c, &c->admin_q, &cmd, NULL) != 0) {
        return false;
    }

    if (verbose) {
        nvme_log("  [nvme] PCI ");
        nvme_log_hex32(((uint32_t)dev->vendor_id << 16) | (uint32_t)dev->device_id);
        nvme_log(" ver=");
        nvme_log_u64((vs >> 16) & 0xFFFFU);
        nvme_log(".");
        nvme_log_u64((vs >> 8) & 0xFFU);
        nvme_log(" model='");
        nvme_log(c->model[0] ? c->model : "NVMe SSD");
        nvme_log("' qdepth=");
        nvme_log_u64(io_depth);
        nvme_log("\n");
    }

    /* 6. Enumerate Active Namespaces (try CNS=0x02 first, fallback to 1..nn) */
    uint32_t active_nsids[NVME_MAX_NAMESPACES];
    size_t active_cnt = 0U;

    memset(c->dma_page, 0, VMM_PAGE_SIZE);
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc   = NVME_ADMIN_IDENTIFY;
    cmd.nsid  = 0U;
    cmd.prp1  = c->dma_page_phys;
    cmd.cdw10 = 0x02U; /* Active Namespace ID list */
    if (nvme_submit_sync_locked(c, &c->admin_q, &cmd, NULL) == 0) {
        const uint32_t *list = (const uint32_t *)c->dma_page;
        for (size_t i = 0U; i < 1024U && active_cnt < NVME_MAX_NAMESPACES; i++) {
            if (list[i] == 0U) { break; }
            active_nsids[active_cnt++] = list[i];
        }
    }

    if (active_cnt == 0U) {
        for (uint32_t nsid = 1U; nsid <= nn && active_cnt < NVME_MAX_NAMESPACES; nsid++) {
            active_nsids[active_cnt++] = nsid;
        }
    }

    for (size_t i = 0U; i < active_cnt; i++) {
        (void)nvme_probe_namespace(c, active_nsids[i], verbose);
    }

    c->active = true;
    nvme_ctrl_count++;
    return c->ns_count > 0U;
}

size_t nvme_init(bool verbose)
{
    nvme_ctrl_count = 0U;
    size_t total_ns = 0U;

    for (size_t i = 0U; i < pci_device_count(); i++) {
        const struct pci_device *dev = pci_get_device(i);
        if (dev == NULL) { continue; }
        if (dev->class_code == PCI_CLASS_MASS_STORAGE &&
            dev->subclass == PCI_SUBCLASS_NVME &&
            dev->prog_if == PCI_PROGIF_NVME) {
            size_t before = nvme_ctrl_count;
            if (nvme_init_controller(dev, verbose) && nvme_ctrl_count > before) {
                total_ns += nvme_ctrls[before].ns_count;
            }
        }
    }
    return total_ns;
}

size_t nvme_controller_count(void)
{
    return nvme_ctrl_count;
}

bool nvme_get_controller_info(size_t index, struct nvme_ctrl_info *out)
{
    if (index >= nvme_ctrl_count || out == NULL || !nvme_ctrls[index].active) {
        return false;
    }
    const struct nvme_controller *c = &nvme_ctrls[index];
    memset(out, 0, sizeof(*out));
    out->bus       = c->pci.bus;
    out->slot      = c->pci.slot;
    out->func      = c->pci.func;
    out->vendor_id = c->pci.vendor_id;
    out->device_id = c->pci.device_id;
    out->version   = c->version;
    out->io_qdepth = c->io_q.depth;
    out->ns_count  = c->ns_count;
    strlcpy(out->model, c->model, sizeof(out->model));
    strlcpy(out->serial, c->serial, sizeof(out->serial));
    return true;
}
