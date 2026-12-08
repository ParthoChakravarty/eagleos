#include <eagleos/lapic.h>
#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>

#define IA32_APIC_BASE_MSR   0x1BU
#define IA32_APIC_BASE_X2    (1ULL << 10)
#define IA32_APIC_BASE_EN    (1ULL << 11)
#define IA32_APIC_BASE_MASK  0x000FFFFFFFFFF000ULL
#define X2APIC_MSR_BASE      0x800U

#define LAPIC_REG_ID         0x020U
#define LAPIC_REG_VERSION    0x030U
#define LAPIC_REG_TPR        0x080U
#define LAPIC_REG_EOI        0x0B0U
#define LAPIC_REG_LDR        0x0D0U
#define LAPIC_REG_DFR        0x0E0U
#define LAPIC_REG_SVR        0x0F0U
#define LAPIC_REG_ESR        0x280U
#define LAPIC_REG_ICR_LOW    0x300U
#define LAPIC_REG_ICR_HIGH   0x310U
#define LAPIC_REG_LVT_TIMER  0x320U
#define LAPIC_REG_LVT_LINT0  0x350U
#define LAPIC_REG_LVT_LINT1  0x360U
#define LAPIC_REG_LVT_ERROR  0x370U
#define LAPIC_REG_TIMER_INIT 0x380U
#define LAPIC_REG_TIMER_CURR 0x390U
#define LAPIC_REG_TIMER_DIV  0x3E0U

#define LAPIC_LVT_MASKED     (1U << 16)
#define LAPIC_TIMER_PERIODIC (1U << 17)
#define LAPIC_SVR_ENABLE     (1U << 8)

#define PIT_COMMAND_PORT     0x43U
#define PIT_CHANNEL2_PORT    0x42U
#define PIT_GATE_PORT        0x61U
#define PIT_CAL_COUNT_10MS   11932U /* 1193182 Hz / 100 = 10 ms */

static volatile uint32_t *lapic_mmio;
static uint64_t lapic_phys_base;
static uint8_t lapic_bsp_id;
static uint32_t lapic_ticks_per_10ms;
static bool lapic_x2apic;
static bool lapic_ready;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

static inline uint64_t read_msr(uint32_t msr)
{
    uint32_t low;
    uint32_t high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static inline void write_msr(uint32_t msr, uint64_t value)
{
    uint32_t low = (uint32_t)(value & 0xFFFFFFFFU);
    uint32_t high = (uint32_t)(value >> 32);
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"(low), "d"(high) : "memory");
}

static bool cpu_has_apic(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile (
        "cpuid"
        : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
        : "a"(1U), "c"(0U)
        : "memory"
    );
    return (d & (1U << 9)) != 0;
}

static uint32_t lapic_read(uint32_t reg)
{
    if (lapic_x2apic) {
        return (uint32_t)read_msr(X2APIC_MSR_BASE + (reg >> 4));
    }
    return lapic_mmio[reg >> 2];
}

static void lapic_write(uint32_t reg, uint32_t value)
{
    if (lapic_x2apic) {
        write_msr(X2APIC_MSR_BASE + (reg >> 4), value);
        return;
    }
    lapic_mmio[reg >> 2] = value;
    /* Read back ID register to flush posted MMIO write. */
    (void)lapic_mmio[LAPIC_REG_ID >> 2];
}

bool lapic_init(uint64_t madt_lapic_phys)
{
    lapic_ready = false;
    lapic_mmio = NULL;
    lapic_phys_base = 0;
    lapic_bsp_id = 0;
    lapic_ticks_per_10ms = 0;
    lapic_x2apic = false;

    if (!cpu_has_apic()) {
        return false;
    }

    uint64_t apic_base_msr = read_msr(IA32_APIC_BASE_MSR);
    if ((apic_base_msr & IA32_APIC_BASE_EN) == 0) {
        apic_base_msr |= IA32_APIC_BASE_EN;
        write_msr(IA32_APIC_BASE_MSR, apic_base_msr);
    }

    lapic_x2apic = (apic_base_msr & IA32_APIC_BASE_X2) != 0;

    if (!lapic_x2apic) {
        uint64_t phys = (madt_lapic_phys != 0)
                            ? madt_lapic_phys
                            : (apic_base_msr & IA32_APIC_BASE_MASK);
        if (phys == 0 || !vmm_is_initialized()) {
            return false;
        }

        lapic_mmio = (volatile uint32_t *)vmm_map_mmio(phys, 4096U);
        if (lapic_mmio == NULL) {
            return false;
        }
        lapic_phys_base = phys;
    }

    uint32_t version = lapic_read(LAPIC_REG_VERSION);
    uint32_t max_lvt = (version >> 16) & 0xFFU;

    /* Mask local interrupt lines during initialization. */
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LVT_MASKED);
    if (max_lvt >= 3U) {
        lapic_write(LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
    }

    /* Stop any running timer left over from firmware. */
    lapic_write(LAPIC_REG_TIMER_INIT, 0);

    if (!lapic_x2apic) {
        lapic_write(LAPIC_REG_DFR, 0xFFFFFFFFU);
        lapic_write(LAPIC_REG_LDR, 0x01000000U);
    }

    /* Clear Error Status Register. */
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_ESR, 0);

    /* Accept all interrupt priorities. */
    lapic_write(LAPIC_REG_TPR, 0);

    /* Software-enable Local APIC with spurious vector 0xFF. */
    lapic_write(LAPIC_REG_SVR, LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);

    uint32_t raw_id = lapic_read(LAPIC_REG_ID);
    lapic_bsp_id = lapic_x2apic ? (uint8_t)(raw_id & 0xFFU)
                                : (uint8_t)(raw_id >> 24);

    lapic_ready = true;
    return true;
}

bool lapic_timer_init(uint8_t vector, uint32_t hz)
{
    if (!lapic_ready || hz == 0) {
        return false;
    }

    /*
     * Calibrate the LAPIC timer against a 10 ms one-shot countdown on
     * PIT Channel 2 (port 0x61 bit 5 goes high when the countdown ends).
     * This works with interrupts disabled on both UEFI and BIOS systems.
     */
    uint8_t gate = inb(PIT_GATE_PORT);
    if (gate == 0xFFU) {
        return false;
    }

    /* Enable PIT channel 2 gate (bit 0) and keep PC speaker muted (bit 1 = 0). */
    uint8_t gate_enabled = (uint8_t)((gate & 0xFCU) | 0x01U);
    uint8_t gate_disabled = (uint8_t)(gate & 0xFCU);

    outb(PIT_GATE_PORT, gate_disabled);

    /* Prepare LAPIC timer: divide by 16, masked one-shot. */
    lapic_write(LAPIC_REG_TIMER_DIV, 0x03U);
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED);

    /* Channel 2, lobyte/hibyte, Mode 0 (interrupt on terminal count), binary. */
    outb(PIT_COMMAND_PORT, 0xB0U);
    outb(PIT_CHANNEL2_PORT, (uint8_t)(PIT_CAL_COUNT_10MS & 0xFFU));
    outb(PIT_CHANNEL2_PORT, (uint8_t)((PIT_CAL_COUNT_10MS >> 8) & 0xFFU));

    /* Start LAPIC countdown immediately after arming PIT channel 2. */
    outb(PIT_GATE_PORT, gate_enabled);
    lapic_write(LAPIC_REG_TIMER_INIT, 0xFFFFFFFFU);

    bool expired = false;
    for (uint32_t spin = 0; spin < 200000U; spin++) {
        if ((inb(PIT_GATE_PORT) & 0x20U) != 0) {
            expired = true;
            break;
        }
        __asm__ volatile ("pause");
    }

    uint32_t remaining = lapic_read(LAPIC_REG_TIMER_CURR);
    lapic_write(LAPIC_REG_TIMER_INIT, 0);
    outb(PIT_GATE_PORT, gate_disabled);

    if (!expired) {
        return false;
    }

    uint32_t elapsed = 0xFFFFFFFFU - remaining;
    if (elapsed == 0) {
        return false;
    }

    lapic_ticks_per_10ms = elapsed;

    uint64_t period = ((uint64_t)elapsed * 100ULL) / (uint64_t)hz;
    if (period == 0) {
        period = 1;
    } else if (period > 0xFFFFFFFFULL) {
        period = 0xFFFFFFFFULL;
    }

    /* Arm periodic LAPIC timer on the requested IDT vector. */
    lapic_write(LAPIC_REG_TIMER_DIV, 0x03U);
    lapic_write(LAPIC_REG_LVT_TIMER, (uint32_t)vector | LAPIC_TIMER_PERIODIC);
    lapic_write(LAPIC_REG_TIMER_INIT, (uint32_t)period);

    return true;
}

void lapic_send_eoi(void)
{
    if (!lapic_ready) {
        return;
    }
    lapic_write(LAPIC_REG_EOI, 0);
}

bool lapic_is_initialized(void)
{
    return lapic_ready;
}

bool lapic_is_x2apic(void)
{
    return lapic_x2apic;
}

uint8_t lapic_get_id(void)
{
    return lapic_bsp_id;
}

uint64_t lapic_get_phys_base(void)
{
    return lapic_phys_base;
}

uint32_t lapic_get_ticks_per_10ms(void)
{
    return lapic_ticks_per_10ms;
}

bool lapic_init_ap(uint8_t timer_vector, uint32_t hz, uint32_t cpu_index)
{
    if (!lapic_ready) { return false; }

    uint64_t apic_base_msr = read_msr(IA32_APIC_BASE_MSR);
    uint64_t want = IA32_APIC_BASE_EN | (lapic_x2apic ? IA32_APIC_BASE_X2 : 0ULL);
    if ((apic_base_msr & want) != want) {
        apic_base_msr |= want;
        write_msr(IA32_APIC_BASE_MSR, apic_base_msr);
    }

    uint32_t version = lapic_read(LAPIC_REG_VERSION);
    uint32_t max_lvt = (version >> 16) & 0xFFU;

    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LVT_MASKED);
    if (max_lvt >= 3U) {
        lapic_write(LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
    }
    lapic_write(LAPIC_REG_TIMER_INIT, 0U);

    if (!lapic_x2apic) {
        lapic_write(LAPIC_REG_DFR, 0xFFFFFFFFU);
        uint32_t log_id = (1U << (cpu_index & 7U)) << 24;
        lapic_write(LAPIC_REG_LDR, log_id);
    }

    lapic_write(LAPIC_REG_ESR, 0U);
    lapic_write(LAPIC_REG_ESR, 0U);
    lapic_write(LAPIC_REG_TPR, 0U);
    lapic_write(LAPIC_REG_SVR, LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);

    if (lapic_ticks_per_10ms > 0U && hz > 0U) {
        uint64_t period = ((uint64_t)lapic_ticks_per_10ms * 100ULL) / (uint64_t)hz;
        if (period == 0ULL) { period = 1ULL; }
        else if (period > 0xFFFFFFFFULL) { period = 0xFFFFFFFFULL; }
        lapic_write(LAPIC_REG_TIMER_DIV, 0x03U);
        lapic_write(LAPIC_REG_LVT_TIMER, (uint32_t)timer_vector | LAPIC_TIMER_PERIODIC);
        lapic_write(LAPIC_REG_TIMER_INIT, (uint32_t)period);
    }
    return true;
}

uint32_t lapic_current_id(void)
{
    if (!lapic_ready) { return 0U; }
    uint32_t raw_id = lapic_read(LAPIC_REG_ID);
    return lapic_x2apic ? raw_id : (raw_id >> 24);
}

static void lapic_wait_icr_idle(void)
{
    for (uint32_t spin = 0U; spin < 100000U; spin++) {
        if ((lapic_read(LAPIC_REG_ICR_LOW) & (1U << 12)) == 0U) {
            return;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
}

void lapic_send_ipi(uint32_t target_lapic_id, uint8_t vector)
{
    if (!lapic_ready) { return; }
    if (lapic_x2apic) {
        uint64_t icr = ((uint64_t)target_lapic_id << 32) | (uint64_t)vector | (1ULL << 14);
        write_msr(X2APIC_MSR_BASE + (LAPIC_REG_ICR_LOW >> 4), icr);
        return;
    }
    lapic_wait_icr_idle();
    lapic_write(LAPIC_REG_ICR_HIGH, (target_lapic_id & 0xFFU) << 24);
    lapic_write(LAPIC_REG_ICR_LOW, (uint32_t)vector | (1U << 14));
    lapic_wait_icr_idle();
}

void lapic_send_ipi_all_excl_self(uint8_t vector)
{
    if (!lapic_ready) { return; }
    if (lapic_x2apic) {
        /* Shorthand 0b11 (All Excluding Self) in bits 19:18, Assert bit 14 */
        uint64_t icr = (uint64_t)vector | (1ULL << 14) | (3ULL << 18);
        write_msr(X2APIC_MSR_BASE + (LAPIC_REG_ICR_LOW >> 4), icr);
        return;
    }
    lapic_wait_icr_idle();
    lapic_write(LAPIC_REG_ICR_HIGH, 0U);
    lapic_write(LAPIC_REG_ICR_LOW, (uint32_t)vector | (1U << 14) | (3U << 18));
    lapic_wait_icr_idle();
}
