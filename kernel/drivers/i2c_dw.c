/*
 * EagleOS v0.12.1 Intel LPSS + Synopsys DesignWare I2C Master Driver
 * Interrupt-friendly atomic bus serialization (never holds cli during I2C waits)
 * with hot IC_TAR/IC_ENABLE fast path for low-latency I2C-HID polling.
 */
#include <eagleos/i2c.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/pci.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DW_IC_CON              0x00U
#define DW_IC_TAR              0x04U
#define DW_IC_DATA_CMD         0x10U
#define DW_IC_SS_SCL_HCNT      0x14U
#define DW_IC_SS_SCL_LCNT      0x18U
#define DW_IC_FS_SCL_HCNT      0x1CU
#define DW_IC_FS_SCL_LCNT      0x20U
#define DW_IC_INTR_STAT        0x2CU
#define DW_IC_INTR_MASK        0x30U
#define DW_IC_RAW_INTR_STAT    0x34U
#define DW_IC_CLR_INTR         0x40U
#define DW_IC_CLR_TX_ABRT      0x54U
#define DW_IC_ENABLE           0x6CU
#define DW_IC_STATUS           0x70U
#define DW_IC_SDA_HOLD         0x7CU
#define DW_IC_TX_ABRT_SOURCE   0x80U
#define DW_IC_ENABLE_STATUS    0x9CU
#define DW_IC_COMP_TYPE        0xFCU

#define DW_IC_COMP_TYPE_VALUE  0x44570140U

#define LPSS_PRV_CLOCKS        0x200U
#define LPSS_PRV_RESETS        0x204U

#define DW_CON_MASTER          (1U << 0)
#define DW_CON_SPEED_FAST      (2U << 1)
#define DW_CON_RESTART_EN      (1U << 5)
#define DW_CON_SLAVE_DISABLE   (1U << 6)

#define DW_CMD_READ            (1U << 8)
#define DW_CMD_STOP            (1U << 9)
#define DW_CMD_RESTART         (1U << 10)

#define DW_STAT_TFNF           (1U << 1)
#define DW_STAT_TFE            (1U << 2)
#define DW_STAT_RFNE           (1U << 3)
#define DW_STAT_MST_ACTIVITY   (1U << 5)

#define DW_INTR_TX_ABRT        (1U << 6)

struct dw_i2c_bus {
    struct i2c_bus_info info;
    volatile uint8_t *mmio;
    volatile uint32_t busy;
    uint8_t active_addr;
    bool enabled;
};

static struct dw_i2c_bus buses[I2C_MAX_BUSES];
static size_t bus_count = 0U;
static bool i2c_verbose = false;

static void i2c_log(const char *msg)
{
    if (i2c_verbose) { console_write(msg); }
    else { serial_write(msg); }
}

static void i2c_log_hex32(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[11];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 8; i++) { buf[2 + i] = hex[(v >> (28 - i * 4)) & 0xFU]; }
    buf[10] = '\0';
    i2c_log(buf);
}

static void i2c_delay_us(uint32_t us)
{
    for (uint32_t i = 0U; i < us; i++) {
        uint8_t dummy;
        __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
    }
}

static inline uint32_t dw_rd(volatile uint8_t *base, uint32_t reg)
{
    return *(volatile const uint32_t *)(base + reg);
}

static inline void dw_wr(volatile uint8_t *base, uint32_t reg, uint32_t val)
{
    *(volatile uint32_t *)(base + reg) = val;
}

static void bus_lock(struct dw_i2c_bus *b)
{
    while (__atomic_exchange_n(&b->busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
}

static void bus_unlock(struct dw_i2c_bus *b)
{
    __atomic_store_n(&b->busy, 0U, __ATOMIC_RELEASE);
}

static void pci_wake_d0(const struct pci_device *dev)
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
                i2c_delay_us(10000U);
            }
            return;
        }
        if (next == cap) { break; }
        cap = next;
    }
}

static bool is_intel_lpss_i2c(const struct pci_device *dev)
{
    if (dev == NULL || dev->vendor_id != 0x8086U) { return false; }
    uint16_t id = dev->device_id;
    if (id >= 0x9D60U && id <= 0x9D65U) { return true; }
    if (id >= 0xA160U && id <= 0xA163U) { return true; }
    if (id >= 0x9DE8U && id <= 0x9DEBU) { return true; }
    if (id >= 0x02E8U && id <= 0x02EBU) { return true; }
    if (id >= 0xA0E8U && id <= 0xA0EBU) { return true; }
    if (id >= 0x51E8U && id <= 0x51EBU) { return true; }
    if (dev->class_code == 0x0CU && dev->subclass == 0x80U) { return true; }
    return false;
}

static bool dw_set_enable(struct dw_i2c_bus *b, bool enable)
{
    uint32_t want = enable ? 1U : 0U;
    dw_wr(b->mmio, DW_IC_ENABLE, want);
    for (uint32_t tries = 0U; tries < 2000U; tries++) {
        if ((dw_rd(b->mmio, DW_IC_ENABLE_STATUS) & 1U) == want) {
            b->enabled = enable;
            return true;
        }
        i2c_delay_us(2U);
    }
    b->enabled = (dw_rd(b->mmio, DW_IC_ENABLE_STATUS) & 1U) != 0U;
    return false;
}

static bool dw_init_controller(struct dw_i2c_bus *b, const struct pci_device *pci)
{
    uint32_t bar0 = pci->bar[0];
    if ((bar0 & 1U) != 0U) { return false; }
    uint64_t phys = (uint64_t)(bar0 & ~0x0FU);
    if (((bar0 >> 1) & 0x03U) == 0x02U) {
        phys |= ((uint64_t)pci->bar[1] << 32);
    }
    if (phys == 0ULL) { return false; }

    pci_wake_d0(pci);
    pci_enable_bus_mastering(pci);

    volatile uint8_t *mmio = (volatile uint8_t *)vmm_map_mmio(phys, 0x1000U);
    if (mmio == NULL) { return false; }

    dw_wr(mmio, LPSS_PRV_RESETS, 0x07U);
    i2c_delay_us(100U);
    uint32_t clk = dw_rd(mmio, LPSS_PRV_CLOCKS);
    if (clk != 0xFFFFFFFFU && (clk & 1U) == 0U) {
        dw_wr(mmio, LPSS_PRV_CLOCKS, clk | 1U);
        i2c_delay_us(100U);
    }

    uint32_t comp = dw_rd(mmio, DW_IC_COMP_TYPE);
    if (comp != DW_IC_COMP_TYPE_VALUE) {
        i2c_log("  [i2c] Skipping non-DW controller comp=");
        i2c_log_hex32(comp);
        i2c_log("\n");
        return false;
    }

    memset(b, 0, sizeof(*b));
    b->mmio = mmio;
    b->active_addr = 0xFFU;

    (void)dw_set_enable(b, false);
    dw_wr(mmio, DW_IC_INTR_MASK, 0U);
    (void)dw_rd(mmio, DW_IC_CLR_INTR);

    uint32_t con = DW_CON_MASTER | DW_CON_SPEED_FAST | DW_CON_RESTART_EN | DW_CON_SLAVE_DISABLE;
    dw_wr(mmio, DW_IC_CON, con);

    uint32_t fs_hcnt = dw_rd(mmio, DW_IC_FS_SCL_HCNT);
    uint32_t fs_lcnt = dw_rd(mmio, DW_IC_FS_SCL_LCNT);
    if (fs_hcnt < 40U || fs_hcnt > 600U || fs_lcnt < 60U || fs_lcnt > 800U) {
        dw_wr(mmio, DW_IC_SS_SCL_HCNT, 520U);
        dw_wr(mmio, DW_IC_SS_SCL_LCNT, 620U);
        dw_wr(mmio, DW_IC_FS_SCL_HCNT, 100U);
        dw_wr(mmio, DW_IC_FS_SCL_LCNT, 176U);
    }
    uint32_t sda_hold = dw_rd(mmio, DW_IC_SDA_HOLD);
    if ((sda_hold & 0xFFFFU) == 0U) {
        dw_wr(mmio, DW_IC_SDA_HOLD, 28U);
    }

    b->info.active = true;
    b->info.bus_index = (uint8_t)bus_count;
    b->info.pci_bus = pci->bus;
    b->info.pci_slot = pci->slot;
    b->info.pci_func = pci->func;
    b->info.vendor_id = pci->vendor_id;
    b->info.device_id = pci->device_id;
    b->info.bar0_phys = phys;
    b->info.comp_type = comp;
    return true;
}

size_t i2c_init(bool verbose)
{
    i2c_verbose = verbose;
    bus_count = 0U;
    memset(buses, 0, sizeof(buses));

    size_t total = pci_device_count();
    for (size_t i = 0U; i < total && bus_count < I2C_MAX_BUSES; i++) {
        const struct pci_device *dev = pci_get_device(i);
        if (!is_intel_lpss_i2c(dev)) { continue; }
        if (dw_init_controller(&buses[bus_count], dev)) {
            i2c_log("  [i2c] Bus online dev=");
            i2c_log_hex32(dev->device_id);
            i2c_log(" BAR0=");
            i2c_log_hex32((uint32_t)buses[bus_count].info.bar0_phys);
            i2c_log("\n");
            bus_count++;
        }
    }
    return bus_count;
}

size_t i2c_bus_count(void) { return bus_count; }

bool i2c_get_bus_info(size_t index, struct i2c_bus_info *out)
{
    if (index >= bus_count || out == NULL) { return false; }
    *out = buses[index].info;
    return true;
}

static bool dw_wait_idle(volatile uint8_t *mmio)
{
    for (uint32_t t = 0U; t < 50000U; t++) {
        uint32_t st = dw_rd(mmio, DW_IC_STATUS);
        if ((st & DW_STAT_TFE) != 0U && (st & DW_STAT_MST_ACTIVITY) == 0U) {
            return true;
        }
        if ((dw_rd(mmio, DW_IC_RAW_INTR_STAT) & DW_INTR_TX_ABRT) != 0U) {
            return false;
        }
        if (t > 200U && (t & 63U) == 0U) { i2c_delay_us(2U); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
    return false;
}

int i2c_xfer(size_t bus_idx, uint8_t addr7,
             const uint8_t *write_buf, size_t write_len,
             uint8_t *read_buf, size_t read_len)
{
    if (bus_idx >= bus_count || !buses[bus_idx].info.active) { return -ENODEV; }
    if (addr7 > 0x7FU) { return -EINVAL; }
    if (write_len == 0U && read_len == 0U) { return 0; }
    if ((write_len > 0U && write_buf == NULL) || (read_len > 0U && read_buf == NULL)) {
        return -EINVAL;
    }

    struct dw_i2c_bus *b = &buses[bus_idx];
    volatile uint8_t *mmio = b->mmio;
    bus_lock(b);

    /* Fast path: keep controller enabled if target addr7 matches and bus is clean */
    if (!b->enabled || b->active_addr != addr7) {
        if (!dw_set_enable(b, false)) {
            bus_unlock(b);
            return -EBUSY;
        }
        dw_wr(mmio, DW_IC_TAR, (uint32_t)(addr7 & 0x7FU));
        b->active_addr = addr7;
        (void)dw_rd(mmio, DW_IC_CLR_INTR);
        (void)dw_rd(mmio, DW_IC_CLR_TX_ABRT);
        if (!dw_set_enable(b, true)) {
            bus_unlock(b);
            return -EIO;
        }
    } else {
        (void)dw_rd(mmio, DW_IC_CLR_INTR);
        (void)dw_rd(mmio, DW_IC_CLR_TX_ABRT);
        /* Drain any stale RX FIFO bytes before starting new transfer */
        for (uint32_t drain = 0U; drain < 32U && (dw_rd(mmio, DW_IC_STATUS) & DW_STAT_RFNE) != 0U; drain++) {
            (void)dw_rd(mmio, DW_IC_DATA_CMD);
        }
    }

    for (size_t i = 0U; i < write_len; i++) {
        uint32_t wait = 0U;
        while ((dw_rd(mmio, DW_IC_STATUS) & DW_STAT_TFNF) == 0U) {
            if ((dw_rd(mmio, DW_IC_RAW_INTR_STAT) & DW_INTR_TX_ABRT) != 0U) {
                b->info.tx_abrt_last = dw_rd(mmio, DW_IC_TX_ABRT_SOURCE);
                (void)dw_rd(mmio, DW_IC_CLR_TX_ABRT);
                (void)dw_set_enable(b, false);
                bus_unlock(b);
                return -EIO;
            }
            if (++wait > 50000U) {
                (void)dw_set_enable(b, false);
                bus_unlock(b);
                return -ETIMEDOUT;
            }
            if ((wait & 63U) == 0U) { i2c_delay_us(2U); }
            else { __asm__ volatile ("pause" ::: "memory"); }
        }
        uint32_t cmd = (uint32_t)write_buf[i];
        if (read_len == 0U && i + 1U == write_len) { cmd |= DW_CMD_STOP; }
        dw_wr(mmio, DW_IC_DATA_CMD, cmd);
    }

    size_t tx_issued = 0U;
    size_t rx_done = 0U;
    uint32_t stalls = 0U;

    while (rx_done < read_len) {
        if ((dw_rd(mmio, DW_IC_RAW_INTR_STAT) & DW_INTR_TX_ABRT) != 0U) {
            b->info.tx_abrt_last = dw_rd(mmio, DW_IC_TX_ABRT_SOURCE);
            (void)dw_rd(mmio, DW_IC_CLR_TX_ABRT);
            (void)dw_set_enable(b, false);
            bus_unlock(b);
            return -EIO;
        }

        bool progress = false;
        while (tx_issued < read_len &&
               (tx_issued - rx_done) < 16U &&
               (dw_rd(mmio, DW_IC_STATUS) & DW_STAT_TFNF) != 0U) {
            uint32_t cmd = DW_CMD_READ;
            if (tx_issued == 0U && write_len > 0U) { cmd |= DW_CMD_RESTART; }
            if (tx_issued + 1U == read_len) { cmd |= DW_CMD_STOP; }
            dw_wr(mmio, DW_IC_DATA_CMD, cmd);
            tx_issued++;
            progress = true;
        }

        while (rx_done < read_len && (dw_rd(mmio, DW_IC_STATUS) & DW_STAT_RFNE) != 0U) {
            read_buf[rx_done++] = (uint8_t)(dw_rd(mmio, DW_IC_DATA_CMD) & 0xFFU);
            progress = true;
        }

        if (!progress) {
            if (++stalls > 100000U) {
                (void)dw_set_enable(b, false);
                bus_unlock(b);
                return -ETIMEDOUT;
            }
            if ((stalls & 63U) == 0U) { i2c_delay_us(2U); }
            else { __asm__ volatile ("pause" ::: "memory"); }
        } else {
            stalls = 0U;
        }
    }

    bool idle_ok = dw_wait_idle(mmio);
    if ((dw_rd(mmio, DW_IC_RAW_INTR_STAT) & DW_INTR_TX_ABRT) != 0U) {
        b->info.tx_abrt_last = dw_rd(mmio, DW_IC_TX_ABRT_SOURCE);
        (void)dw_rd(mmio, DW_IC_CLR_TX_ABRT);
        (void)dw_set_enable(b, false);
        bus_unlock(b);
        return -EIO;
    }

    if (!idle_ok) { (void)dw_set_enable(b, false); }
    bus_unlock(b);
    return idle_ok ? 0 : -ETIMEDOUT;
}

bool i2c_probe_addr(size_t bus_idx, uint8_t addr7)
{
    uint8_t dummy = 0U;
    return i2c_xfer(bus_idx, addr7, NULL, 0U, &dummy, 1U) == 0;
}
