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
 *   %gs:0  -> kernel_rsp
 *   %gs:8  -> user_rsp
 * Offsets 16..36 are read with single-instruction %gs loads for migration-safe access.
 */
struct cpu_local {
    uint64_t kernel_rsp;              /* offset 0  */
    uint64_t user_rsp;                /* offset 8  */
    struct cpu_local *self;           /* offset 16 */
    int32_t  current_slot;            /* offset 24 */
    int32_t  idle_slot;               /* offset 28 */
    int32_t  prev_slot;               /* offset 32 */
    uint32_t cpu_index;               /* offset 36 */
    uint32_t lapic_id;                /* offset 40 */
    uint32_t processor_id;            /* offset 44 */
    volatile uint32_t online;         /* offset 48 */
    uint32_t reserved0;               /* offset 52 */
    volatile uint64_t timer_ticks;    /* offset 56 */
    volatile uint64_t busy_ticks;     /* offset 64 */
    volatile uint64_t idle_ticks;     /* offset 72 */
    volatile uint64_t ctx_switches;   /* offset 80 */
    volatile uint64_t tlb_shootdowns; /* offset 88 */
    volatile uint64_t ipi_rescheds;   /* offset 96 */
} __attribute__((aligned(64)));

_Static_assert(offsetof(struct cpu_local, kernel_rsp)   == 0U,  "cpu_local.kernel_rsp must be at offset 0");
_Static_assert(offsetof(struct cpu_local, user_rsp)     == 8U,  "cpu_local.user_rsp must be at offset 8");
_Static_assert(offsetof(struct cpu_local, self)         == 16U, "cpu_local.self must be at offset 16");
_Static_assert(offsetof(struct cpu_local, current_slot) == 24U, "cpu_local.current_slot must be at offset 24");
_Static_assert(offsetof(struct cpu_local, idle_slot)    == 28U, "cpu_local.idle_slot must be at offset 28");
_Static_assert(offsetof(struct cpu_local, prev_slot)    == 32U, "cpu_local.prev_slot must be at offset 32");
_Static_assert(offsetof(struct cpu_local, cpu_index)    == 36U, "cpu_local.cpu_index must be at offset 36");

struct smp_cpu_info {
    uint32_t cpu_index;
    uint32_t lapic_id;
    uint32_t processor_id;
    bool     online;
    bool     is_bsp;
    uint64_t timer_ticks;
    uint64_t busy_ticks;
    uint64_t idle_ticks;
    uint64_t ctx_switches;
    uint64_t tlb_shootdowns;
    uint64_t ipi_rescheds;
};

void smp_init_bsp(void);
size_t smp_init(const struct limine_mp_response *mp_resp, bool verbose);

struct cpu_local *smp_current_cpu(void);
struct cpu_local *smp_cpu_by_index(uint32_t cpu_index);
uint32_t smp_current_cpu_index(void);
int32_t  smp_current_slot(void);
int32_t  smp_current_idle_slot(void);
bool     smp_is_bsp(void);
bool     smp_cpu_is_online(uint32_t cpu_index);

size_t   smp_detected_count(void);
size_t   smp_online_count(void);
bool     smp_get_cpu_info(size_t index, struct smp_cpu_info *out);
uint64_t smp_total_tlb_shootdowns(void);

void smp_on_timer_tick(void);
void smp_account_tick(bool was_idle);
void smp_account_switch(void);

void smp_tlb_shootdown(uint64_t virt_addr, size_t page_count);
void smp_send_resched_ipi(uint32_t target_cpu_index);
void smp_handle_tlb_ipi(void);
void smp_handle_resched_ipi(void);
__attribute__((noreturn)) void smp_handle_halt_ipi(void);
void smp_halt_other_cpus(void);

#endif
