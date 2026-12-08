#include <eagleos/ahci.h>
#include <eagleos/blkdev.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/pci.h>
#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* PCI class codes for AHCI 1.x HBA */
#define PCI_CLASS_MASS_STORAGE 0x01U
#define PCI_SUBCLASS_SATA      0x06U
#define PCI_PROGIF_AHCI        0x01U

/* AHCI Generic Host Control registers */
#define HBA_REG_CAP            0x00U
#define HBA_REG_GHC            0x04U
#define HBA_REG_IS             0x08U
#define HBA_REG_PI             0x0CU
#define HBA_REG_VS             0x10U
#define HBA_REG_CAP2           0x24U
#define HBA_REG_BOHC           0x28U

#define HBA_GHC_HR             (1U << 0)
#define HBA_GHC_IE             (1U << 1)
#define HBA_GHC_AE             (1U << 31)

#define HBA_CAP2_BOH           (1U << 0)
#define HBA_BOHC_BOS           (1U << 0)
#define HBA_BOHC_OOS           (1U << 1)
#define HBA_BOHC_BB            (1U << 4)

/* AHCI Port registers (base = 0x100 + port * 0x80) */
#define PORT_REG_CLB           0x00U
#define PORT_REG_CLBU          0x04U
#define PORT_REG_FB            0x08U
#define PORT_REG_FBU           0x0CU
#define PORT_REG_IS            0x10U
#define PORT_REG_IE            0x14U
#define PORT_REG_CMD           0x18U
#define PORT_REG_TFD           0x20U
#define PORT_REG_SIG           0x24U
#define PORT_REG_SSTS          0x28U
#define PORT_REG_SCTL          0x2CU
#define PORT_REG_SERR          0x30U
#define PORT_REG_SACT          0x34U
#define PORT_REG_CI            0x38U

#define PORT_CMD_ST            (1U << 0)
#define PORT_CMD_FRE           (1U << 4)
#define PORT_CMD_FR            (1U << 14)
#define PORT_CMD_CR            (1U << 15)

#define PORT_IS_TFES           (1U << 30)

#define PORT_SSTS_DET_PRESENT  3U
#define PORT_SSTS_IPM_ACTIVE   1U

#define SATA_SIG_ATA           0x00000101U

/* ATA commands & status bits */
#define FIS_TYPE_REG_H2D       0x27U
#define ATA_CMD_READ_DMA_EX    0x25U
#define ATA_CMD_WRITE_DMA_EX   0x35U
#define ATA_CMD_IDENTIFY       0xECU
#define ATA_DEV_ERR            0x01U
#define ATA_DEV_DRQ            0x08U
#define ATA_DEV_DF             0x20U
#define ATA_DEV_BUSY           0x80U

#define AHCI_MAX_DRIVES        4U
#define AHCI_BOUNCE_SECTORS    8U /* 4 KiB bounce buffer */
#define AHCI_POLL_TIMEOUT      50000000U
#define AHCI_HANDOFF_TIMEOUT   5000000U

struct ahci_cmd_header {
    uint8_t  cfl_a_w_p;    /* bits 0..4: CFL in dwords, 5: A, 6: W, 7: P */
    uint8_t  r_b_c_pmp;    /* bits 0: R, 1: B, 2: C, 4..7: PMP */
    uint16_t prdtl;
    volatile uint32_t prdbc;
    uint32_t ctba;
    uint32_t ctbau;
    uint32_t rsv[4];
} __attribute__((packed));

struct ahci_prdt_entry {
    uint32_t dba;
    uint32_t dbau;
    uint32_t rsv0;
    uint32_t dbc_i;        /* bits 0..21: byte count - 1, bit 31: I */
} __attribute__((packed));

struct ahci_fis_reg_h2d {
    uint8_t  fis_type;
    uint8_t  pmport_c;     /* bit 7: Command (1) vs Control (0) */
    uint8_t  command;
    uint8_t  featurel;
    uint8_t  lba0;
    uint8_t  lba1;
    uint8_t  lba2;
    uint8_t  device;
    uint8_t  lba3;
    uint8_t  lba4;
    uint8_t  lba5;
    uint8_t  featureh;
    uint8_t  countl;
    uint8_t  counth;
    uint8_t  icc;
    uint8_t  control;
    uint8_t  rsv1[4];
} __attribute__((packed));

struct ahci_cmd_table {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t rsv[48];
    struct ahci_prdt_entry prdt[1];
} __attribute__((packed));

_Static_assert(sizeof(struct ahci_cmd_header) == 32U, "ahci_cmd_header must be 32 bytes");
_Static_assert(sizeof(struct ahci_prdt_entry) == 16U, "ahci_prdt_entry must be 16 bytes");
_Static_assert(sizeof(struct ahci_fis_reg_h2d) == 20U, "ahci_fis_reg_h2d must be 20 bytes");
_Static_assert(sizeof(struct ahci_cmd_table) == 144U, "ahci_cmd_table must be 144 bytes");

struct ahci_drive {
    volatile uint8_t *port_mmio;
    void *dma_meta;        /* 4 KiB page: [0..1023]=CLB, [1024..1279]=FB, [2048..2191]=CTBA */
    uint8_t *bounce_buf;   /* 4 KiB page */
    uint64_t clb_phys;
    uint64_t fb_phys;
    uint64_t ctba_phys;
    uint64_t bounce_phys;
    spinlock_t lock;
    struct blkdev dev;
};

static struct ahci_drive drives[AHCI_MAX_DRIVES];
static size_t drive_count = 0;

static inline uint32_t mmio_read32(volatile uint8_t *base, uint32_t offset)
{
    return *(volatile const uint32_t *)(base + offset);
}

static inline void mmio_write32(volatile uint8_t *base, uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)(base + offset) = value;
}

static bool ahci_port_stop(volatile uint8_t *port)
{
    uint32_t cmd = mmio_read32(port, PORT_REG_CMD);
    cmd &= ~PORT_CMD_ST;
    mmio_write32(port, PORT_REG_CMD, cmd);

    uint32_t spins = AHCI_HANDOFF_TIMEOUT;
    while ((mmio_read32(port, PORT_REG_CMD) & PORT_CMD_CR) != 0U) {
        if (--spins == 0U) { return false; }
        __asm__ volatile ("pause");
    }

    cmd = mmio_read32(port, PORT_REG_CMD);
    cmd &= ~PORT_CMD_FRE;
    mmio_write32(port, PORT_REG_CMD, cmd);

    spins = AHCI_HANDOFF_TIMEOUT;
    while ((mmio_read32(port, PORT_REG_CMD) & PORT_CMD_FR) != 0U) {
        if (--spins == 0U) { return false; }
        __asm__ volatile ("pause");
    }
    return true;
}

static void ahci_port_start(volatile uint8_t *port)
{
    uint32_t spins = AHCI_HANDOFF_TIMEOUT;
    while ((mmio_read32(port, PORT_REG_CMD) & PORT_CMD_CR) != 0U && spins > 0U) {
        spins--;
        __asm__ volatile ("pause");
    }

    uint32_t cmd = mmio_read32(port, PORT_REG_CMD);
    cmd |= PORT_CMD_FRE;
    mmio_write32(port, PORT_REG_CMD, cmd);

    cmd |= PORT_CMD_ST;
    mmio_write32(port, PORT_REG_CMD, cmd);
}

static int ahci_issue_cmd_locked(
    struct ahci_drive *drv,
    uint8_t ata_cmd,
    bool is_write,
    uint64_t lba,
    uint16_t sector_count
)
{
    volatile uint8_t *port = drv->port_mmio;

    /* Wait until drive is neither busy nor requesting data. */
    uint32_t spins = AHCI_POLL_TIMEOUT;
    while ((mmio_read32(port, PORT_REG_TFD) & (ATA_DEV_BUSY | ATA_DEV_DRQ)) != 0U) {
        if (--spins == 0U) { return -EIO; }
        __asm__ volatile ("pause");
    }

    /* Clear pending port interrupts and errors. */
    mmio_write32(port, PORT_REG_IS, 0xFFFFFFFFU);
    mmio_write32(port, PORT_REG_SERR, 0xFFFFFFFFU);

    struct ahci_cmd_header *hdr = (struct ahci_cmd_header *)drv->dma_meta;
    memset(hdr, 0, sizeof(*hdr));
    hdr->cfl_a_w_p = (uint8_t)((sizeof(struct ahci_fis_reg_h2d) / 4U) | (is_write ? (1U << 6) : 0U));
    hdr->prdtl = 1U;
    hdr->prdbc = 0U;
    hdr->ctba = (uint32_t)(drv->ctba_phys & 0xFFFFFFFFULL);
    hdr->ctbau = 0U;

    struct ahci_cmd_table *tbl = (struct ahci_cmd_table *)((uint8_t *)drv->dma_meta + 2048U);
    memset(tbl, 0, sizeof(*tbl));

    struct ahci_fis_reg_h2d *fis = (struct ahci_fis_reg_h2d *)tbl->cfis;
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->pmport_c = 0x80U; /* Command FIS */
    fis->command = ata_cmd;
    fis->device = (ata_cmd == ATA_CMD_IDENTIFY) ? 0U : (1U << 6); /* LBA mode */
    fis->lba0 = (uint8_t)(lba & 0xFFU);
    fis->lba1 = (uint8_t)((lba >> 8) & 0xFFU);
    fis->lba2 = (uint8_t)((lba >> 16) & 0xFFU);
    fis->lba3 = (uint8_t)((lba >> 24) & 0xFFU);
    fis->lba4 = (uint8_t)((lba >> 32) & 0xFFU);
    fis->lba5 = (uint8_t)((lba >> 40) & 0xFFU);
    fis->countl = (uint8_t)(sector_count & 0xFFU);
    fis->counth = (uint8_t)((sector_count >> 8) & 0xFFU);

    uint32_t bytes = (uint32_t)sector_count * BLKDEV_SECTOR_SIZE;
    tbl->prdt[0].dba = (uint32_t)(drv->bounce_phys & 0xFFFFFFFFULL);
    tbl->prdt[0].dbau = 0U;
    tbl->prdt[0].rsv0 = 0U;
    tbl->prdt[0].dbc_i = (bytes - 1U) | (1U << 31);

    __asm__ volatile ("mfence" ::: "memory");
    mmio_write32(port, PORT_REG_CI, 1U);

    spins = AHCI_POLL_TIMEOUT;
    for (;;) {
        uint32_t ci = mmio_read32(port, PORT_REG_CI);
        uint32_t is = mmio_read32(port, PORT_REG_IS);
        if ((is & PORT_IS_TFES) != 0U) {
            return -EIO;
        }
        if ((ci & 1U) == 0U) {
            break;
        }
        if (--spins == 0U) {
            return -EIO;
        }
        __asm__ volatile ("pause");
    }

    uint32_t tfd = mmio_read32(port, PORT_REG_TFD);
    if ((tfd & (ATA_DEV_ERR | ATA_DEV_DF)) != 0U) {
        return -EIO;
    }

    __asm__ volatile ("mfence" ::: "memory");
    return 0;
}

static int ahci_rw_sectors(struct blkdev *dev, uint64_t lba, size_t count, void *buf, bool is_write)
{
    struct ahci_drive *drv = (struct ahci_drive *)dev->driver_data;
    if (drv == NULL) { return -ENODEV; }

    uint8_t *ptr = (uint8_t *)buf;
    size_t remaining = count;
    uint64_t cur_lba = lba;

    while (remaining > 0U) {
        size_t chunk = (remaining > AHCI_BOUNCE_SECTORS) ? AHCI_BOUNCE_SECTORS : remaining;
        size_t chunk_bytes = chunk * BLKDEV_SECTOR_SIZE;

        uint64_t irq = spinlock_irq_save(&drv->lock);
        if (is_write) {
            memcpy(drv->bounce_buf, ptr, chunk_bytes);
        }
        int rc = ahci_issue_cmd_locked(
            drv,
            is_write ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX,
            is_write,
            cur_lba,
            (uint16_t)chunk
        );
        if (rc == 0 && !is_write) {
            memcpy(ptr, drv->bounce_buf, chunk_bytes);
        }
        spinlock_irq_restore(&drv->lock, irq);

        if (rc < 0) { return rc; }
        ptr += chunk_bytes;
        cur_lba += (uint64_t)chunk;
        remaining -= chunk;
    }
    return 0;
}

static int ahci_read_sectors(struct blkdev *dev, uint64_t lba, size_t count, void *buf)
{
    return ahci_rw_sectors(dev, lba, count, buf, false);
}

static int ahci_write_sectors(struct blkdev *dev, uint64_t lba, size_t count, const void *buf)
{
    return ahci_rw_sectors(dev, lba, count, (void *)(uintptr_t)buf, true);
}

static const struct blkdev_ops ahci_blkdev_ops = {
    .read_sectors = ahci_read_sectors,
    .write_sectors = ahci_write_sectors
};

static bool ahci_init_port(volatile uint8_t *abar, uint32_t port_num)
{
    if (drive_count >= AHCI_MAX_DRIVES) { return false; }

    volatile uint8_t *port = abar + 0x100U + port_num * 0x80U;
    uint32_t ssts = mmio_read32(port, PORT_REG_SSTS);
    uint32_t det = ssts & 0x0FU;
    uint32_t ipm = (ssts >> 8) & 0x0FU;
    if (det != PORT_SSTS_DET_PRESENT || ipm != PORT_SSTS_IPM_ACTIVE) {
        return false;
    }

    uint32_t sig = mmio_read32(port, PORT_REG_SIG);
    if (sig != SATA_SIG_ATA) {
        return false;
    }

    if (!ahci_port_stop(port)) {
        return false;
    }

    void *dma_meta = pmm_alloc_contiguous_low32(1U);
    void *bounce = pmm_alloc_contiguous_low32(1U);
    if (dma_meta == NULL || bounce == NULL) {
        if (dma_meta != NULL) { pmm_free_contiguous(dma_meta, 1U); }
        if (bounce != NULL) { pmm_free_contiguous(bounce, 1U); }
        return false;
    }

    uint64_t meta_phys = pmm_virt_to_phys(dma_meta);
    uint64_t bounce_phys = pmm_virt_to_phys(bounce);

    struct ahci_drive *drv = &drives[drive_count];
    memset(drv, 0, sizeof(*drv));
    drv->port_mmio = port;
    drv->dma_meta = dma_meta;
    drv->bounce_buf = (uint8_t *)bounce;
    drv->clb_phys = meta_phys;
    drv->fb_phys = meta_phys + 1024ULL;
    drv->ctba_phys = meta_phys + 2048ULL;
    drv->bounce_phys = bounce_phys;
    spinlock_init(&drv->lock);

    mmio_write32(port, PORT_REG_CLB, (uint32_t)(drv->clb_phys & 0xFFFFFFFFULL));
    mmio_write32(port, PORT_REG_CLBU, 0U);
    mmio_write32(port, PORT_REG_FB, (uint32_t)(drv->fb_phys & 0xFFFFFFFFULL));
    mmio_write32(port, PORT_REG_FBU, 0U);
    mmio_write32(port, PORT_REG_IE, 0U);
    mmio_write32(port, PORT_REG_IS, 0xFFFFFFFFU);
    mmio_write32(port, PORT_REG_SERR, 0xFFFFFFFFU);

    ahci_port_start(port);

    /* Query exact sector capacity via ATA IDENTIFY DEVICE (0xEC). */
    memset(drv->bounce_buf, 0, BLKDEV_SECTOR_SIZE);
    if (ahci_issue_cmd_locked(drv, ATA_CMD_IDENTIFY, false, 0ULL, 1U) < 0) {
        (void)ahci_port_stop(port);
        pmm_free_contiguous(dma_meta, 1U);
        pmm_free_contiguous(bounce, 1U);
        return false;
    }

    const uint16_t *id = (const uint16_t *)drv->bounce_buf;
    uint64_t sectors = 0;
    if ((id[83] & (1U << 10)) != 0U) {
        sectors = (uint64_t)id[100] |
                  ((uint64_t)id[101] << 16) |
                  ((uint64_t)id[102] << 32) |
                  ((uint64_t)id[103] << 48);
    }
    if (sectors == 0ULL) {
        sectors = (uint64_t)id[60] | ((uint64_t)id[61] << 16);
    }
    if (sectors == 0ULL) {
        (void)ahci_port_stop(port);
        pmm_free_contiguous(dma_meta, 1U);
        pmm_free_contiguous(bounce, 1U);
        return false;
    }

    drv->dev.name[0] = 's';
    drv->dev.name[1] = 'd';
    drv->dev.name[2] = (char)('a' + (char)drive_count);
    drv->dev.name[3] = '\0';
    drv->dev.sector_count = sectors;
    drv->dev.sector_size = BLKDEV_SECTOR_SIZE;
    drv->dev.read_only = false;
    drv->dev.ops = &ahci_blkdev_ops;
    drv->dev.driver_data = drv;

    if (!blkdev_register(&drv->dev)) {
        (void)ahci_port_stop(port);
        pmm_free_contiguous(dma_meta, 1U);
        pmm_free_contiguous(bounce, 1U);
        return false;
    }

    drive_count++;
    return true;
}

static void ahci_bios_handoff(volatile uint8_t *abar)
{
    uint32_t cap2 = mmio_read32(abar, HBA_REG_CAP2);
    if ((cap2 & HBA_CAP2_BOH) == 0U) {
        return;
    }

    uint32_t bohc = mmio_read32(abar, HBA_REG_BOHC);
    mmio_write32(abar, HBA_REG_BOHC, bohc | HBA_BOHC_OOS);

    uint32_t spins = AHCI_HANDOFF_TIMEOUT;
    while ((mmio_read32(abar, HBA_REG_BOHC) & HBA_BOHC_BOS) != 0U && spins > 0U) {
        spins--;
        __asm__ volatile ("pause");
    }

    if ((mmio_read32(abar, HBA_REG_BOHC) & HBA_BOHC_BB) != 0U) {
        spins = AHCI_HANDOFF_TIMEOUT;
        while ((mmio_read32(abar, HBA_REG_BOHC) & HBA_BOHC_BB) != 0U && spins > 0U) {
            spins--;
            __asm__ volatile ("pause");
        }
    }
}

size_t ahci_init(void)
{
    drive_count = 0;
    size_t count = pci_device_count();

    for (size_t i = 0; i < count && drive_count < AHCI_MAX_DRIVES; i++) {
        const struct pci_device *dev = pci_get_device(i);
        if (dev == NULL ||
            dev->class_code != PCI_CLASS_MASS_STORAGE ||
            dev->subclass != PCI_SUBCLASS_SATA ||
            dev->prog_if != PCI_PROGIF_AHCI) {
            continue;
        }

        uint32_t bar5 = dev->bar[5];
        if (bar5 == 0U || (bar5 & 1U) != 0U) {
            continue;
        }

        pci_enable_bus_mastering(dev);
        uint64_t abar_phys = (uint64_t)(bar5 & ~0xFU);
        volatile uint8_t *abar = (volatile uint8_t *)vmm_map_mmio(abar_phys, 0x2000U);
        if (abar == NULL) {
            continue;
        }

        ahci_bios_handoff(abar);

        /* Enable AHCI mode and mask global HBA interrupts (polled DMA I/O). */
        uint32_t ghc = mmio_read32(abar, HBA_REG_GHC);
        ghc = (ghc | HBA_GHC_AE) & ~HBA_GHC_IE;
        mmio_write32(abar, HBA_REG_GHC, ghc);

        uint32_t pi = mmio_read32(abar, HBA_REG_PI);
        for (uint32_t p = 0; p < 32U && drive_count < AHCI_MAX_DRIVES; p++) {
            if ((pi & (1U << p)) != 0U) {
                (void)ahci_init_port(abar, p);
            }
        }
    }

    return drive_count;
}
