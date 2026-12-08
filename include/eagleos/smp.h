#ifndef EAGLEOS_SMP_H
#define EAGLEOS_SMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SMP_MAX_CPUS 16U

struct limine_mp_response;

/*
 * Per-CPU state anchored at IA32_GS_BASE while executing in Ring 0
 * (and IA32_KERNEL_GS_BASE while executing in Ring 3).
 *
 * Offsets 0 and 8 are hardcoded by kernel/arch/x86_64/syscall_entry.S:
 *   %gs:0 -> kernel_rsp
 *   %gs:8 -> user_rsp
 * Offset 16 is self-pointer for fast O(1) smp_current_cpu() reads.
 */
struct cpu_local {
    uint64_t kernel_rsp;
    uint64_t user_rsp;
    struct cpu_local *self;
    uint32_t cpu_index;
    uint32_t lapic_id;
    uint32_t processor_id;
    volatile uint32_t online;
    volatile uint64_t timer_ticks;
    volatile uint64_t tlb_shootdowns;
    volatile uint64_t ipi_rescheds;
} __attribute__((aligned(64)));

_Static_assert(offsetof(struct cpu_local, kernel_rsp) == 0U, "cpu_local.kernel_rsp must be at offset 0");
_Static_assert(offsetof(struct cpu_local, user_rsp) == 8U,   "cpu_local.user_rsp must be at offset 8");
_Static_assert(offsetof(struct cpu_local, self) == 16U,      "cpu_local.self must be at offset 16");

struct smp_cpu_info {
    uint32_t cpu_index;
    uint32_t lapic_id;
    uint32_t processor_id;
    bool     online;
    bool     is_bsp;
    uint64_t timer_ticks;
    uint64_t tlb_shootdowns;
    uint64_t ipi_rescheds;
};

void smp_init_bsp(void);
size_t smp_init(const struct limine_mp_response *mp_resp, bool verbose);

struct cpu_local *smp_current_cpu(void);
uint32_t smp_current_cpu_index(void);
bool smp_is_bsp(void);

size_t smp_detected_count(void);
size_t smp_online_count(void);
bool smp_get_cpu_info(size_t index, struct smp_cpu_info *out);
uint64_t smp_total_tlb_shootdowns(void);

void smp_on_timer_tick(void);
void smp_tlb_shootdown(uint64_t virt_addr, size_t page_count);
void smp_handle_tlb_ipi(void);
void smp_handle_resched_ipi(void);
__attribute__((noreturn)) void smp_handle_halt_ipi(void);
void smp_halt_other_cpus(void);

#endif
