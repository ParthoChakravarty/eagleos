/*
 * EagleOS v0.19.0 (Phase 19.1) — SMP Multi-Core AP Bring-Up, Per-CPU Architecture,
 * AP LAPIC Timers, & Synchronous IPI TLB Shootdowns.
 */
#include <eagleos/smp.h>
#include <eagleos/console.h>
#include <eagleos/gdt.h>
#include <eagleos/idt.h>
#include <eagleos/irq.h>
#include <eagleos/lapic.h>
#include <eagleos/serial.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>
#include <eagleos/timer.h>
#include <eagleos/vmm.h>

#include <limine.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IA32_GS_BASE_MSR        0xC0000101U
#define IA32_KERNEL_GS_BASE_MSR 0xC0000102U
#define SMP_TLB_INVLPG_LIMIT    16U

extern void fpu_enable_hw(void);

static struct cpu_local cpus[SMP_MAX_CPUS];
static bool smp_bsp_gs_ready = false;
static uint32_t detected_cpus = 1U;
static volatile uint32_t online_cpus = 1U;
static volatile uint64_t total_tlb_shootdowns = 0ULL;

/* Synchronous IPI TLB shootdown mailbox */
static spinlock_t tlb_lock = SPINLOCK_INIT;
static volatile uint64_t tlb_req_virt = 0ULL;
static volatile size_t   tlb_req_pages = 0U;
static volatile uint32_t tlb_req_acks = 0U;

static inline void smp_wrmsr(uint32_t msr, uint64_t value)
{
    uint32_t low  = (uint32_t)(value & 0xFFFFFFFFU);
    uint32_t high = (uint32_t)(value >> 32);
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"(low), "d"(high) : "memory");
}

static inline void smp_load_gs_base(struct cpu_local *cpu)
{
    smp_wrmsr(IA32_GS_BASE_MSR, (uint64_t)(uintptr_t)cpu);
    smp_wrmsr(IA32_KERNEL_GS_BASE_MSR, 0ULL);
}

static inline void smp_invlpg_local(uint64_t virt)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
}

static inline void smp_flush_cr3_local(void)
{
    uint64_t cr3;
    __asm__ volatile ("movq %%cr3, %0" : "=r"(cr3));
    __asm__ volatile ("movq %0, %%cr3" : : "r"(cr3) : "memory");
}

static void smp_delay_us(uint32_t us)
{
    for (uint32_t i = 0U; i < us; i++) {
        uint8_t dummy;
        __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
    }
}

static void smp_log(bool verbose, const char *s)
{
    if (verbose) { console_write(s); }
    else { serial_write(s); }
}

static void smp_log_u32(bool verbose, uint32_t v)
{
    char buf[16];
    size_t n = 0U;
    if (v == 0U) { smp_log(verbose, "0"); return; }
    while (v > 0U && n < sizeof(buf) - 1U) {
        buf[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    char out[16];
    for (size_t i = 0U; i < n; i++) { out[i] = buf[n - 1U - i]; }
    out[n] = '\0';
    smp_log(verbose, out);
}

void smp_init_bsp(void)
{
    memset(cpus, 0, sizeof(cpus));
    spinlock_init(&tlb_lock);

    cpus[0].self         = &cpus[0];
    cpus[0].cpu_index    = 0U;
    cpus[0].lapic_id     = 0U;
    cpus[0].processor_id = 0U;
    cpus[0].online       = 1U;

    detected_cpus = 1U;
    __atomic_store_n(&online_cpus, 1U, __ATOMIC_RELEASE);

    smp_load_gs_base(&cpus[0]);
    smp_bsp_gs_ready = true;
}

struct cpu_local *smp_current_cpu(void)
{
    if (!smp_bsp_gs_ready) {
        return &cpus[0];
    }
    struct cpu_local *ptr;
    __asm__ volatile ("movq %%gs:16, %0" : "=r"(ptr));
    return (ptr != NULL) ? ptr : &cpus[0];
}

uint32_t smp_current_cpu_index(void)
{
    return smp_current_cpu()->cpu_index;
}

bool smp_is_bsp(void)
{
    return smp_current_cpu_index() == 0U;
}

/*
 * Application Processor (AP) entry point invoked by Limine MP protocol.
 * Limine enters with 64-bit long mode, higher-half mapping, interrupts disabled,
 * and a dedicated 64 KiB bootstrap stack per AP.
 */
static __attribute__((noreturn)) void smp_ap_entry(struct limine_mp_info *info)
{
    __asm__ volatile ("cli" ::: "memory");

    uint32_t idx = (info != NULL) ? (uint32_t)info->extra_argument : 1U;
    if (idx == 0U || idx >= SMP_MAX_CPUS) {
        for (;;) { __asm__ volatile ("cli; hlt" ::: "memory"); }
    }

    /* 1. Adopt kernel PML4 and Write-Combining IA32_PAT configuration */
    if (vmm_is_initialized()) {
        vmm_switch_address_space(vmm_kernel_space());
        vmm_init_ap_pat();
    }

    /* 2. Load this AP's private GDT, TSS, and 16 KiB IST1 double-fault stack */
    gdt_init_cpu(idx);

    /* 3. Share the kernel's read-only IDT */
    idt_load();

    /* 4. Enable FPU/SSE/FXSAVE on this AP */
    fpu_enable_hw();

    /* 5. Anchor per-CPU cpu_local at IA32_GS_BASE (must follow gdt_load!) */
    cpus[idx].self      = &cpus[idx];
    cpus[idx].cpu_index = idx;
    smp_load_gs_base(&cpus[idx]);

    /* 6. Configure SYSCALL/SYSRET MSRs on this AP */
    syscall_init_cpu();

    /* 7. Enable this AP's Local APIC and periodic 100 Hz LAPIC timer */
    (void)lapic_init_ap((uint8_t)IRQ_TIMER_VECTOR, TIMER_HZ, idx);
    cpus[idx].lapic_id = lapic_current_id();

    /* 8. Announce AP online to BSP */
    __atomic_store_n(&cpus[idx].online, 1U, __ATOMIC_RELEASE);
    __atomic_fetch_add(&online_cpus, 1U, __ATOMIC_ACQ_REL);

    /* 9. Enable interrupts so this AP services LAPIC timers and IPI TLB shootdowns */
    __asm__ volatile ("sti" ::: "memory");
    for (;;) {
        __asm__ volatile ("hlt" ::: "memory");
    }
}

size_t smp_init(const struct limine_mp_response *mp_resp, bool verbose)
{
    if (!smp_bsp_gs_ready) {
        smp_init_bsp();
    }

    if (lapic_is_initialized()) {
        cpus[0].lapic_id = lapic_get_id();
    }

    if (mp_resp == NULL || mp_resp->cpus == NULL || mp_resp->cpu_count <= 1ULL) {
        detected_cpus = 1U;
        return 1U;
    }

    uint32_t bsp_lapic = mp_resp->bsp_lapic_id;
    cpus[0].lapic_id = bsp_lapic;

    uint32_t next_idx = 1U;
    for (uint64_t i = 0ULL; i < mp_resp->cpu_count; i++) {
        struct limine_mp_info *info = mp_resp->cpus[i];
        if (info == NULL) { continue; }
        if (info->lapic_id == bsp_lapic) {
            cpus[0].processor_id = info->processor_id;
            continue;
        }
        if (next_idx >= SMP_MAX_CPUS) { break; }

        uint32_t idx = next_idx++;
        memset(&cpus[idx], 0, sizeof(cpus[idx]));
        cpus[idx].self         = &cpus[idx];
        cpus[idx].cpu_index    = idx;
        cpus[idx].lapic_id     = info->lapic_id;
        cpus[idx].processor_id = info->processor_id;
        cpus[idx].online       = 0U;

        info->extra_argument = (uint64_t)idx;
        __atomic_store_n(&info->goto_address, smp_ap_entry, __ATOMIC_RELEASE);

        /* Wait up to 250 ms for this AP to come online */
        for (uint32_t ms = 0U; ms < 250U; ms++) {
            if (__atomic_load_n(&cpus[idx].online, __ATOMIC_ACQUIRE) != 0U) {
                break;
            }
            smp_delay_us(1000U);
        }

        if (__atomic_load_n(&cpus[idx].online, __ATOMIC_ACQUIRE) != 0U) {
            smp_log(verbose, "  [smp] AP #"); smp_log_u32(verbose, idx);
            smp_log(verbose, " online (LAPIC "); smp_log_u32(verbose, cpus[idx].lapic_id);
            smp_log(verbose, ")\n");
        } else {
            smp_log(verbose, "  [smp] WARN: AP #"); smp_log_u32(verbose, idx);
            smp_log(verbose, " did not respond\n");
        }
    }

    detected_cpus = next_idx;
    return (size_t)__atomic_load_n(&online_cpus, __ATOMIC_ACQUIRE);
}

size_t smp_detected_count(void)
{
    return (size_t)detected_cpus;
}

size_t smp_online_count(void)
{
    return (size_t)__atomic_load_n(&online_cpus, __ATOMIC_ACQUIRE);
}

bool smp_get_cpu_info(size_t index, struct smp_cpu_info *out)
{
    if (out == NULL || index >= (size_t)detected_cpus || index >= SMP_MAX_CPUS) {
        return false;
    }
    const struct cpu_local *c = &cpus[index];
    out->cpu_index      = c->cpu_index;
    out->lapic_id       = c->lapic_id;
    out->processor_id   = c->processor_id;
    out->online         = (__atomic_load_n(&c->online, __ATOMIC_ACQUIRE) != 0U);
    out->is_bsp         = (index == 0U);
    out->timer_ticks    = __atomic_load_n(&c->timer_ticks, __ATOMIC_RELAXED);
    out->tlb_shootdowns = __atomic_load_n(&c->tlb_shootdowns, __ATOMIC_RELAXED);
    out->ipi_rescheds   = __atomic_load_n(&c->ipi_rescheds, __ATOMIC_RELAXED);
    return true;
}

uint64_t smp_total_tlb_shootdowns(void)
{
    return __atomic_load_n(&total_tlb_shootdowns, __ATOMIC_RELAXED);
}

void smp_on_timer_tick(void)
{
    struct cpu_local *c = smp_current_cpu();
    __atomic_fetch_add(&c->timer_ticks, 1ULL, __ATOMIC_RELAXED);
}

static inline uint64_t smp_read_rflags(void)
{
    uint64_t f;
    __asm__ volatile ("pushfq\n\tpopq %0" : "=r"(f) : : "memory");
    return f;
}

void smp_tlb_shootdown(uint64_t virt_addr, size_t page_count)
{
    uint32_t on = __atomic_load_n(&online_cpus, __ATOMIC_ACQUIRE);
    if (on <= 1U || !lapic_is_initialized()) {
        return;
    }
    uint32_t expected_acks = on - 1U;

    /*
     * Disable local IRQs while holding tlb_lock so a timer tick can NEVER
     * preempt the holder into another thread that faults (with IF=0) and
     * spins forever on tlb_lock. Between retries, restore caller's IF so
     * concurrent shootdown IPIs from another CPU can still be serviced.
     */
    uint64_t saved_rflags = smp_read_rflags();
    for (;;) {
        __asm__ volatile ("cli" ::: "memory");
        if (spinlock_try_acquire(&tlb_lock)) {
            break;
        }
        if ((saved_rflags & (1ULL << 9)) != 0ULL) {
            __asm__ volatile ("sti" ::: "memory");
        }
        __asm__ volatile ("pause" ::: "memory");
    }

    __atomic_store_n(&tlb_req_virt, virt_addr, __ATOMIC_RELAXED);
    __atomic_store_n(&tlb_req_pages, page_count, __ATOMIC_RELAXED);
    __atomic_store_n(&tlb_req_acks, 0U, __ATOMIC_RELEASE);

    lapic_send_ipi_all_excl_self((uint8_t)IRQ_IPI_TLB_VECTOR);

    for (uint32_t spin = 0U; spin < 5000000U; spin++) {
        if (__atomic_load_n(&tlb_req_acks, __ATOMIC_ACQUIRE) >= expected_acks) {
            break;
        }
        __asm__ volatile ("pause" ::: "memory");
    }

    __atomic_fetch_add(&total_tlb_shootdowns, 1ULL, __ATOMIC_RELAXED);
    spinlock_release(&tlb_lock);

    if ((saved_rflags & (1ULL << 9)) != 0ULL) {
        __asm__ volatile ("sti" ::: "memory");
    }
}

void smp_handle_tlb_ipi(void)
{
    uint64_t va = tlb_req_virt;
    size_t pages = tlb_req_pages;

    if (pages == 0U || pages > SMP_TLB_INVLPG_LIMIT) {
        smp_flush_cr3_local();
    } else {
        for (size_t i = 0U; i < pages; i++) {
            smp_invlpg_local(va + (uint64_t)i * VMM_PAGE_SIZE);
        }
    }

    struct cpu_local *c = smp_current_cpu();
    __atomic_fetch_add(&c->tlb_shootdowns, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&tlb_req_acks, 1U, __ATOMIC_RELEASE);
}

void smp_handle_resched_ipi(void)
{
    struct cpu_local *c = smp_current_cpu();
    __atomic_fetch_add(&c->ipi_rescheds, 1ULL, __ATOMIC_RELAXED);
}

__attribute__((noreturn)) void smp_handle_halt_ipi(void)
{
    __asm__ volatile ("cli" ::: "memory");
    struct cpu_local *c = smp_current_cpu();
    __atomic_store_n(&c->online, 0U, __ATOMIC_RELEASE);
    for (;;) {
        __asm__ volatile ("cli; hlt" ::: "memory");
    }
}

void smp_halt_other_cpus(void)
{
    if (__atomic_load_n(&online_cpus, __ATOMIC_ACQUIRE) <= 1U || !lapic_is_initialized()) {
        return;
    }
    lapic_send_ipi_all_excl_self((uint8_t)IRQ_IPI_HALT_VECTOR);
}
