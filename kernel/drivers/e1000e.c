/*
 * EagleOS v0.10.0 Dedicated Intel e1000e Driver (kernel/drivers/e1000e.c)
 * Supports:
 *   - Intel 82574L PCIe (8086:10D3) — QEMU -device e1000e
 *   - Intel I219-LM / I219-V PCH-LP (8086:15D7, 8086:15D8, 8086:15B7, 8086:15B8)
 */
#include <eagleos/e1000e.h>
#include <eagleos/console.h>
#include <eagleos/serial.h>
#include <eagleos/errno.h>
#include <eagleos/net.h>
#include <eagleos/pci.h>
#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>

#define INTEL_PCI_VENDOR     0x8086U
#define E1000E_DEV_82574L    0x10D3U
#define E1000E_DEV_I219_LM2  0x15B7U
#define E1000E_DEV_I219_V2   0x15B8U
#define E1000E_DEV_I219_LM4  0x15D7U
#define E1000E_DEV_I219_V4   0x15D8U

/* e1000e MMIO register offsets */
#define E1000_REG_CTRL        0x0000U
#define E1000_REG_STATUS      0x0008U
#define E1000_REG_EERD        0x0014U
#define E1000_REG_ICR         0x00C0U
#define E1000_REG_IMS         0x00D0U
#define E1000_REG_IMC         0x00D8U
#define E1000_REG_RCTL        0x0100U
#define E1000_REG_TCTL        0x0400U
#define E1000_REG_TIPG        0x0410U
#define E1000_REG_EXTCNF_CTRL 0x0F00U

#define E1000_REG_RDBAL       0x2800U
#define E1000_REG_RDBAH       0x2804U
#define E1000_REG_RDLEN       0x2808U
#define E1000_REG_RDH         0x2810U
#define E1000_REG_RDT         0x2818U

#define E1000_REG_TDBAL       0x3800U
#define E1000_REG_TDBAH       0x3804U
#define E1000_REG_TDLEN       0x3808U
#define E1000_REG_TDH         0x3810U
#define E1000_REG_TDT         0x3818U

#define E1000_REG_MTA         0x5200U
#define E1000_REG_RAL0        0x5400U
#define E1000_REG_RAH0        0x5404U

#define E1000_CTRL_GIO_MD     (1U << 2)
#define E1000_CTRL_LRST       (1U << 3)
#define E1000_CTRL_SLU        (1U << 6)
#define E1000_CTRL_ILOS       (1U << 7)
#define E1000_CTRL_RST        (1U << 26)
#define E1000_STATUS_LU       (1U << 1)
#define E1000_STATUS_GIO_ME   (1U << 19)
#define E1000_EXTCNF_SWFLAG   (1U << 5)

#define E1000_RCTL_EN         (1U << 1)
#define E1000_RCTL_BAM        (1U << 15)
#define E1000_RCTL_SECRC      (1U << 26)

#define E1000_TCTL_EN         (1U << 1)
#define E1000_TCTL_PSP        (1U << 3)
#define E1000_TCTL_CT_SHIFT   4U
#define E1000_TCTL_COLD_SHIFT 12U

#define E1000_TXD_CMD_EOP     (1U << 0)
#define E1000_TXD_CMD_IFCS    (1U << 1)
#define E1000_TXD_CMD_RS      (1U << 3)
#define E1000_TXD_STAT_DD     (1U << 0)
#define E1000_RXD_STAT_DD     (1U << 0)
#define E1000_RXD_STAT_EOP    (1U << 1)

#define E1000_RAH_AV          (1U << 31)

#define E1000E_RX_DESC_COUNT  32U
#define E1000E_TX_DESC_COUNT  16U
#define E1000E_BUF_STRIDE     2048U
#define E1000E_MMIO_LEN       0x20000U
#define E1000E_TX_TIMEOUT     2000000U

struct e1000_rx_desc {
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} __attribute__((packed));

struct e1000_tx_desc {
    uint64_t addr;
    uint16_t length;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
} __attribute__((packed));

struct e1000e_state {
    volatile uint8_t *mmio;
    bool is_pch;
    uint16_t device_id;

    volatile struct e1000_rx_desc *rx_ring;
    uint64_t rx_ring_phys;
    uint8_t *rx_bufs;
    uint64_t rx_bufs_phys;
    uint16_t rx_cur;

    volatile struct e1000_tx_desc *tx_ring;
    uint64_t tx_ring_phys;
    uint8_t *tx_bufs;
    uint64_t tx_bufs_phys;
    uint16_t tx_tail;

    spinlock_t rx_lock;
    spinlock_t tx_lock;
    struct netdev dev;
};

static struct e1000e_state e1000e_nic;
static bool e1000e_online = false;

static inline uint32_t mmio_read32(volatile uint8_t *base, uint32_t reg)
{
    return *(volatile const uint32_t *)(base + reg);
}

static inline void mmio_write32(volatile uint8_t *base, uint32_t reg, uint32_t val)
{
    *(volatile uint32_t *)(base + reg) = val;
}

static bool e1000e_verbose = false;

static void e1000e_log(const char *msg)
{
    if (e1000e_verbose) {
        console_write(msg);
    } else {
        serial_write(msg);
    }
}

static void e1000e_log_hex32(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[11];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 8; i++) {
        buf[2 + i] = hex[(v >> (28 - i * 4)) & 0xFU];
    }
    buf[10] = '\0';
    e1000e_log(buf);
}

static void e1000e_io_delay_us(uint32_t us)
{
    for (uint32_t i = 0U; i < us; i++) {
        uint8_t dummy;
        __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
    }
}

static void e1000e_wake_d0(const struct pci_device *dev)
{
    uint16_t status = pci_read_config16(dev->bus, dev->slot, dev->func, 0x06U);
    if ((status & (1U << 4)) == 0U) { return; }

    uint8_t cap = (uint8_t)(pci_read_config16(dev->bus, dev->slot, dev->func, 0x34U) & 0xFCU);
    for (uint32_t hops = 0U; cap != 0U && hops < 48U; hops++) {
        uint16_t hdr = pci_read_config16(dev->bus, dev->slot, dev->func, cap);
        uint8_t cap_id = (uint8_t)(hdr & 0xFFU);
        uint8_t next = (uint8_t)((hdr >> 8) & 0xFCU);
        if (cap_id == 0x01U) {
            uint16_t pmcsr = pci_read_config16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 4U));
            if ((pmcsr & 0x0003U) != 0U) {
                pmcsr = (uint16_t)(pmcsr & ~0x0003U);
                pci_write_config16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 4U), pmcsr);
                e1000e_io_delay_us(10000U);
            }
            return;
        }
        if (next == cap) { break; }
        cap = next;
    }
}

static bool mac_is_valid(const uint8_t mac[6])
{
    bool all_zero = true;
    bool all_ff = true;
    for (size_t i = 0; i < 6U; i++) {
        if (mac[i] != 0x00U) { all_zero = false; }
        if (mac[i] != 0xFFU) { all_ff = false; }
    }
    if (all_zero || all_ff) { return false; }
    if ((mac[0] & 0x01U) != 0U) { return false; } /* Multicast bit */
    return true;
}

static bool e1000e_read_mac_ral(volatile uint8_t *mmio, uint8_t mac_out[6])
{
    uint32_t ral = mmio_read32(mmio, E1000_REG_RAL0);
    uint32_t rah = mmio_read32(mmio, E1000_REG_RAH0);
    uint8_t tmp[6];
    tmp[0] = (uint8_t)(ral & 0xFFU);
    tmp[1] = (uint8_t)((ral >> 8) & 0xFFU);
    tmp[2] = (uint8_t)((ral >> 16) & 0xFFU);
    tmp[3] = (uint8_t)((ral >> 24) & 0xFFU);
    tmp[4] = (uint8_t)(rah & 0xFFU);
    tmp[5] = (uint8_t)((rah >> 8) & 0xFFU);
    if (!mac_is_valid(tmp)) { return false; }
    memcpy(mac_out, tmp, 6U);
    return true;
}

static bool e1000e_read_eerd_word(volatile uint8_t *mmio, uint8_t word_addr, uint16_t *out)
{
    /* 82574L EERD format: START=bit 0, DONE=bit 1, ADDR=bits[15:2], DATA=bits[31:16] */
    mmio_write32(mmio, E1000_REG_EERD, ((uint32_t)word_addr << 2) | 1U);
    for (uint32_t i = 0; i < 100000U; i++) {
        uint32_t v = mmio_read32(mmio, E1000_REG_EERD);
        if ((v & 0x02U) != 0U) {
            *out = (uint16_t)(v >> 16);
            return true;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    return false;
}

static bool e1000e_read_mac_eeprom(volatile uint8_t *mmio, uint8_t mac_out[6])
{
    uint16_t w0 = 0U, w1 = 0U, w2 = 0U;
    if (!e1000e_read_eerd_word(mmio, 0U, &w0) ||
        !e1000e_read_eerd_word(mmio, 1U, &w1) ||
        !e1000e_read_eerd_word(mmio, 2U, &w2)) {
        return false;
    }
    uint8_t tmp[6];
    tmp[0] = (uint8_t)(w0 & 0xFFU);
    tmp[1] = (uint8_t)((w0 >> 8) & 0xFFU);
    tmp[2] = (uint8_t)(w1 & 0xFFU);
    tmp[3] = (uint8_t)((w1 >> 8) & 0xFFU);
    tmp[4] = (uint8_t)(w2 & 0xFFU);
    tmp[5] = (uint8_t)((w2 >> 8) & 0xFFU);
    if (!mac_is_valid(tmp)) { return false; }
    memcpy(mac_out, tmp, 6U);
    return true;
}

static bool e1000e_acquire_swflag(volatile uint8_t *mmio)
{
    for (uint32_t i = 0; i < 10000U; i++) {
        uint32_t ext = mmio_read32(mmio, E1000_REG_EXTCNF_CTRL);
        if ((ext & E1000_EXTCNF_SWFLAG) == 0U) {
            mmio_write32(mmio, E1000_REG_EXTCNF_CTRL, ext | E1000_EXTCNF_SWFLAG);
            ext = mmio_read32(mmio, E1000_REG_EXTCNF_CTRL);
            if ((ext & E1000_EXTCNF_SWFLAG) != 0U) {
                return true;
            }
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    return false;
}

static void e1000e_release_swflag(volatile uint8_t *mmio)
{
    uint32_t ext = mmio_read32(mmio, E1000_REG_EXTCNF_CTRL);
    mmio_write32(mmio, E1000_REG_EXTCNF_CTRL, ext & ~E1000_EXTCNF_SWFLAG);
}

static int e1000e_send(struct netdev *dev, const void *frame, size_t len)
{
    struct e1000e_state *st = (struct e1000e_state *)dev->driver_data;
    if (st == NULL || frame == NULL || len == 0U || len > NET_ETH_MAX_FRAME) {
        return -EINVAL;
    }
    if (!dev->up) {
        return -ENETDOWN;
    }

    size_t wire_len = (len < NET_ETH_MIN_FRAME) ? NET_ETH_MIN_FRAME : len;
    if (wire_len > E1000E_BUF_STRIDE) {
        return -EMSGSIZE;
    }

    uint64_t irq = spinlock_irq_save(&st->tx_lock);

    uint16_t slot = st->tx_tail;
    uint32_t spins = 0U;
    while ((st->tx_ring[slot].status & E1000_TXD_STAT_DD) == 0U) {
        if (++spins >= E1000E_TX_TIMEOUT) {
            dev->tx_errors++;
            spinlock_irq_restore(&st->tx_lock, irq);
            return -EIO;
        }
        __asm__ volatile ("pause" ::: "memory");
    }

    uint8_t *buf = st->tx_bufs + (size_t)slot * E1000E_BUF_STRIDE;
    memcpy(buf, frame, len);
    if (wire_len > len) {
        memset(buf + len, 0, wire_len - len);
    }

    st->tx_ring[slot].addr = st->tx_bufs_phys + (uint64_t)slot * E1000E_BUF_STRIDE;
    st->tx_ring[slot].length = (uint16_t)wire_len;
    st->tx_ring[slot].cso = 0U;
    st->tx_ring[slot].cmd = (uint8_t)(E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS | E1000_TXD_CMD_RS);
    st->tx_ring[slot].status = 0U;
    st->tx_ring[slot].css = 0U;
    st->tx_ring[slot].special = 0U;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint16_t next = (uint16_t)((slot + 1U) % E1000E_TX_DESC_COUNT);
    st->tx_tail = next;
    mmio_write32(st->mmio, E1000_REG_TDT, (uint32_t)next);

    dev->tx_packets++;
    dev->tx_bytes += wire_len;

    spinlock_irq_restore(&st->tx_lock, irq);
    return 0;
}

static size_t e1000e_poll_rx(struct netdev *dev)
{
    struct e1000e_state *st = (struct e1000e_state *)dev->driver_data;
    if (st == NULL) { return 0U; }

    dev->link_up = (mmio_read32(st->mmio, E1000_REG_STATUS) & E1000_STATUS_LU) != 0U;

    static uint8_t rx_scratch[NET_ETH_MAX_FRAME + 32U];
    size_t processed = 0U;

    for (size_t budget = 0U; budget < 32U; budget++) {
        uint64_t irq = spinlock_irq_save(&st->rx_lock);

        uint16_t slot = st->rx_cur;
        uint8_t status = st->rx_ring[slot].status;
        if ((status & E1000_RXD_STAT_DD) == 0U) {
            spinlock_irq_restore(&st->rx_lock, irq);
            break;
        }

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint16_t raw_len = st->rx_ring[slot].length;
        uint8_t errs = st->rx_ring[slot].errors;
        size_t frame_len = 0U;

        if ((status & E1000_RXD_STAT_EOP) != 0U && errs == 0U &&
            raw_len >= NET_ETH_HDR_LEN && raw_len <= sizeof(rx_scratch)) {
            const uint8_t *src = st->rx_bufs + (size_t)slot * E1000E_BUF_STRIDE;
            memcpy(rx_scratch, src, raw_len);
            frame_len = raw_len;
        } else if (errs != 0U) {
            dev->rx_errors++;
        }

        st->rx_ring[slot].status = 0U;
        st->rx_ring[slot].errors = 0U;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        st->rx_cur = (uint16_t)((slot + 1U) % E1000E_RX_DESC_COUNT);
        mmio_write32(st->mmio, E1000_REG_RDT, (uint32_t)slot);

        if (frame_len > 0U) {
            dev->rx_packets++;
            dev->rx_bytes += frame_len;
        }

        spinlock_irq_restore(&st->rx_lock, irq);

        if (frame_len > 0U && dev->up) {
            net_rx_frame(dev, rx_scratch, frame_len);
            processed++;
        }
    }

    return processed;
}

static const struct netdev_ops e1000e_ops = {
    .send_frame = e1000e_send,
    .poll_rx = e1000e_poll_rx
};

static const struct pci_device *find_e1000e_pci(bool *is_pch_out)
{
    static const struct {
        uint16_t id;
        bool is_pch;
    } supported[] = {
        { E1000E_DEV_82574L,   false },
        { E1000E_DEV_I219_LM4, true  },
        { E1000E_DEV_I219_V4,  true  },
        { E1000E_DEV_I219_LM2, true  },
        { E1000E_DEV_I219_V2,  true  },
    };

    for (size_t i = 0U; i < sizeof(supported) / sizeof(supported[0]); i++) {
        const struct pci_device *dev = pci_find_device(INTEL_PCI_VENDOR, supported[i].id);
        if (dev != NULL) {
            *is_pch_out = supported[i].is_pch;
            return dev;
        }
    }
    return NULL;
}

bool e1000e_init(bool verbose)
{
    e1000e_online = false;
    e1000e_verbose = verbose;
    bool is_pch = false;
    const struct pci_device *pci = find_e1000e_pci(&is_pch);
    if (pci == NULL) {
        return false;
    }

    uint32_t bar0 = pci->bar[0];
    if ((bar0 & 1U) != 0U) {
        return false; /* Expected MMIO BAR0 */
    }
    uint64_t mmio_phys = (uint64_t)(bar0 & ~0x0FU);
    if (((bar0 >> 1) & 0x03U) == 0x02U) {
        mmio_phys |= ((uint64_t)pci->bar[1] << 32);
    }
    if (mmio_phys == 0ULL) {
        return false;
    }

    e1000e_log("  [e1000e] PCI dev="); e1000e_log_hex32(pci->device_id);
    e1000e_log(" BAR0="); e1000e_log_hex32((uint32_t)mmio_phys); e1000e_log("\n");

    e1000e_wake_d0(pci);
    pci_enable_bus_mastering(pci);

    volatile uint8_t *mmio = (volatile uint8_t *)vmm_map_mmio(mmio_phys, E1000E_MMIO_LEN);
    if (mmio == NULL) {
        e1000e_log("  [e1000e] vmm_map_mmio failed\n");
        return false;
    }

    uint32_t st0 = mmio_read32(mmio, E1000_REG_STATUS);
    uint32_t ctrl0 = mmio_read32(mmio, E1000_REG_CTRL);
    e1000e_log("  [e1000e] STATUS="); e1000e_log_hex32(st0);
    e1000e_log(" CTRL="); e1000e_log_hex32(ctrl0); e1000e_log("\n");
    if (st0 == 0xFFFFFFFFU && ctrl0 == 0xFFFFFFFFU) {
        e1000e_log("  [e1000e] MMIO unresponsive (0xFFFFFFFF); skipping NIC\n");
        return false;
    }

    /* 1. Read MAC address BEFORE reset (UEFI pre-populates RAL0/RAH0 on PCH I219-LM). */
    uint8_t mac[6];
    bool have_mac = e1000e_read_mac_ral(mmio, mac);
    if (!have_mac && !is_pch) {
        have_mac = e1000e_read_mac_eeprom(mmio, mac);
    }
    if (!have_mac) {
        static const uint8_t fallback[6] = { 0x52U, 0x54U, 0x00U, 0xE1U, 0x00U, 0x0EU };
        memcpy(mac, fallback, 6U);
    }

    /* 2. Intel PCH-safe quiesce + MAC reset (ich8lan sequence). */
    e1000e_log("  [e1000e] Quiescing DMA and resetting MAC...\n");
    mmio_write32(mmio, E1000_REG_IMC, 0xFFFFFFFFU);
    mmio_write32(mmio, E1000_REG_RCTL, 0U);
    mmio_write32(mmio, E1000_REG_TCTL, E1000_TCTL_PSP);
    (void)mmio_read32(mmio, E1000_REG_STATUS);
    e1000e_io_delay_us(5000U);

    uint32_t ctrl = mmio_read32(mmio, E1000_REG_CTRL);
    mmio_write32(mmio, E1000_REG_CTRL, ctrl | E1000_CTRL_GIO_MD);
    for (uint32_t i = 0U; i < 5000U; i++) {
        if ((mmio_read32(mmio, E1000_REG_STATUS) & E1000_STATUS_GIO_ME) == 0U) {
            break;
        }
        e1000e_io_delay_us(10U);
    }

    bool swflag_held = is_pch ? e1000e_acquire_swflag(mmio) : false;

    ctrl = mmio_read32(mmio, E1000_REG_CTRL);
    mmio_write32(mmio, E1000_REG_CTRL, ctrl | E1000_CTRL_RST);
    e1000e_io_delay_us(20000U);
    for (uint32_t i = 0U; i < 5000U; i++) {
        if ((mmio_read32(mmio, E1000_REG_CTRL) & E1000_CTRL_RST) == 0U) {
            break;
        }
        e1000e_io_delay_us(10U);
    }

    mmio_write32(mmio, E1000_REG_IMC, 0xFFFFFFFFU);
    (void)mmio_read32(mmio, E1000_REG_ICR);

    ctrl = mmio_read32(mmio, E1000_REG_CTRL);
    ctrl |= E1000_CTRL_SLU;
    ctrl &= ~(E1000_CTRL_LRST | E1000_CTRL_ILOS | E1000_CTRL_GIO_MD);
    mmio_write32(mmio, E1000_REG_CTRL, ctrl);

    if (swflag_held) {
        e1000e_release_swflag(mmio);
    }
    e1000e_log("  [e1000e] Reset complete; allocating DMA rings...\n");

    /* 3. Program MAC into RAL0/RAH0 and clear multicast filter table (MTA). */
    uint32_t ral = (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) |
                   ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24);
    uint32_t rah = (uint32_t)mac[4] | ((uint32_t)mac[5] << 8) | E1000_RAH_AV;
    mmio_write32(mmio, E1000_REG_RAL0, ral);
    mmio_write32(mmio, E1000_REG_RAH0, rah);
    for (uint32_t i = 0; i < 128U; i++) {
        mmio_write32(mmio, E1000_REG_MTA + i * 4U, 0U);
    }

    /* 4. Allocate low-32 DMA rings & buffers. */
    size_t rx_pages = (E1000E_RX_DESC_COUNT * E1000E_BUF_STRIDE + PMM_PAGE_SIZE - 1U) / PMM_PAGE_SIZE;
    size_t tx_pages = (E1000E_TX_DESC_COUNT * E1000E_BUF_STRIDE + PMM_PAGE_SIZE - 1U) / PMM_PAGE_SIZE;

    uint8_t *ring_page = (uint8_t *)pmm_alloc_contiguous_low32(1U);
    uint8_t *rx_bufs = (uint8_t *)pmm_alloc_contiguous_low32(rx_pages);
    uint8_t *tx_bufs = (uint8_t *)pmm_alloc_contiguous_low32(tx_pages);
    if (ring_page == NULL || rx_bufs == NULL || tx_bufs == NULL) {
        if (ring_page != NULL) { pmm_free_contiguous(ring_page, 1U); }
        if (rx_bufs != NULL) { pmm_free_contiguous(rx_bufs, rx_pages); }
        if (tx_bufs != NULL) { pmm_free_contiguous(tx_bufs, tx_pages); }
        return false;
    }
    memset(ring_page, 0, PMM_PAGE_SIZE);
    memset(rx_bufs, 0, rx_pages * PMM_PAGE_SIZE);
    memset(tx_bufs, 0, tx_pages * PMM_PAGE_SIZE);

    memset(&e1000e_nic, 0, sizeof(e1000e_nic));
    spinlock_init(&e1000e_nic.rx_lock);
    spinlock_init(&e1000e_nic.tx_lock);
    e1000e_nic.mmio = mmio;
    e1000e_nic.is_pch = is_pch;
    e1000e_nic.device_id = pci->device_id;

    uint64_t ring_phys = pmm_virt_to_phys(ring_page);
    e1000e_nic.rx_ring = (volatile struct e1000_rx_desc *)ring_page;
    e1000e_nic.rx_ring_phys = ring_phys;
    e1000e_nic.tx_ring = (volatile struct e1000_tx_desc *)(ring_page + 2048U);
    e1000e_nic.tx_ring_phys = ring_phys + 2048ULL;
    e1000e_nic.rx_bufs = rx_bufs;
    e1000e_nic.rx_bufs_phys = pmm_virt_to_phys(rx_bufs);
    e1000e_nic.tx_bufs = tx_bufs;
    e1000e_nic.tx_bufs_phys = pmm_virt_to_phys(tx_bufs);

    e1000e_log("  [e1000e] DMA ready; enabling RX/TX rings...\n");
    /* 5. Configure RX ring & enable receiver. */
    for (uint16_t i = 0U; i < E1000E_RX_DESC_COUNT; i++) {
        e1000e_nic.rx_ring[i].addr = e1000e_nic.rx_bufs_phys + (uint64_t)i * E1000E_BUF_STRIDE;
        e1000e_nic.rx_ring[i].status = 0U;
    }
    mmio_write32(mmio, E1000_REG_RDBAL, (uint32_t)(e1000e_nic.rx_ring_phys & 0xFFFFFFFFULL));
    mmio_write32(mmio, E1000_REG_RDBAH, (uint32_t)(e1000e_nic.rx_ring_phys >> 32));
    mmio_write32(mmio, E1000_REG_RDLEN, (uint32_t)(E1000E_RX_DESC_COUNT * sizeof(struct e1000_rx_desc)));
    mmio_write32(mmio, E1000_REG_RDH, 0U);
    mmio_write32(mmio, E1000_REG_RDT, E1000E_RX_DESC_COUNT - 1U);
    mmio_write32(mmio, E1000_REG_RCTL, E1000_RCTL_EN | E1000_RCTL_BAM | E1000_RCTL_SECRC);

    /* 6. Configure TX ring & enable transmitter. */
    for (uint16_t i = 0U; i < E1000E_TX_DESC_COUNT; i++) {
        e1000e_nic.tx_ring[i].addr = e1000e_nic.tx_bufs_phys + (uint64_t)i * E1000E_BUF_STRIDE;
        e1000e_nic.tx_ring[i].status = E1000_TXD_STAT_DD;
    }
    mmio_write32(mmio, E1000_REG_TDBAL, (uint32_t)(e1000e_nic.tx_ring_phys & 0xFFFFFFFFULL));
    mmio_write32(mmio, E1000_REG_TDBAH, (uint32_t)(e1000e_nic.tx_ring_phys >> 32));
    mmio_write32(mmio, E1000_REG_TDLEN, (uint32_t)(E1000E_TX_DESC_COUNT * sizeof(struct e1000_tx_desc)));
    mmio_write32(mmio, E1000_REG_TDH, 0U);
    mmio_write32(mmio, E1000_REG_TDT, 0U);
    mmio_write32(mmio, E1000_REG_TIPG, 10U | (8U << 10) | (6U << 20));
    mmio_write32(mmio, E1000_REG_TCTL,
                 E1000_TCTL_EN | E1000_TCTL_PSP |
                 (15U << E1000_TCTL_CT_SHIFT) | (64U << E1000_TCTL_COLD_SHIFT));

    /* 7. Register netdev (eth0 if first NIC, else eth1) with IP=0.0.0.0 for DHCP. */
    strlcpy(e1000e_nic.dev.name, (netdev_count() == 0U) ? "eth0" : "eth1",
            sizeof(e1000e_nic.dev.name));
    memcpy(e1000e_nic.dev.mac, mac, 6U);
    e1000e_nic.dev.mtu = NET_ETH_MTU;
    e1000e_nic.dev.up = true;
    e1000e_nic.dev.link_up = (mmio_read32(mmio, E1000_REG_STATUS) & E1000_STATUS_LU) != 0U;
    e1000e_nic.dev.ip_addr = 0U;
    e1000e_nic.dev.netmask = 0U;
    e1000e_nic.dev.gateway = 0U;
    e1000e_nic.dev.ops = &e1000e_ops;
    e1000e_nic.dev.driver_data = &e1000e_nic;

    e1000e_online = netdev_register(&e1000e_nic.dev);
    return e1000e_online;
}
