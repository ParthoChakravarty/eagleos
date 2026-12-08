#include <stdint.h>
#include <stddef.h>

#include <eagleos/gdt.h>

#define DOUBLE_FAULT_STACK_SIZE 16384

struct tss64 {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

struct gdt_register {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

/*
 * GDT layout (matches x86-64 SYSCALL/SYSRET selector math):
 *   0 (0x00): Null
 *   1 (0x08): Kernel code (64-bit, DPL=0)
 *   2 (0x10): Kernel data (DPL=0)
 *   3 (0x18): User data   (DPL=3) -> SYSRET SS = (0x10 + 8) | 3 = 0x1B
 *   4 (0x20): User code   (64-bit, DPL=3) -> SYSRET CS = (0x10 + 16) | 3 = 0x23
 *   5-6 (0x28): 64-bit TSS
 */
static uint64_t gdt[7] __attribute__((aligned(16)));
static struct tss64 tss;

static uint8_t double_fault_stack[DOUBLE_FAULT_STACK_SIZE]
    __attribute__((aligned(16)));

bool gdt_is_ist1_stack(uintptr_t address)
{
    uintptr_t start = (uintptr_t)&double_fault_stack[0];
    uintptr_t end = (uintptr_t)&double_fault_stack[DOUBLE_FAULT_STACK_SIZE];
    return address >= start && address < end;
}

void gdt_set_kernel_stack(uint64_t rsp0)
{
    tss.rsp0 = rsp0;
}

uint64_t gdt_get_kernel_stack(void)
{
    return tss.rsp0;
}

extern void gdt_load(const struct gdt_register *gdtr);

static void gdt_set_tss(uint64_t *low, uint64_t *high)
{
    uintptr_t base = (uintptr_t)&tss;
    uint32_t limit = sizeof(tss) - 1;

    uint64_t descriptor = 0;
    descriptor |= (uint64_t)(limit & 0xFFFF);
    descriptor |= (uint64_t)(base & 0xFFFF) << 16;
    descriptor |= (uint64_t)((base >> 16) & 0xFF) << 32;
    descriptor |= 0x89ULL << 40;
    descriptor |= (uint64_t)((limit >> 16) & 0x0F) << 48;
    descriptor |= (uint64_t)((base >> 24) & 0xFF) << 56;

    *low = descriptor;
    *high = (uint64_t)(base >> 32);
}

void gdt_init(void)
{
    __asm__ volatile ("cli" ::: "memory");

    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFFULL;
    gdt[2] = 0x00CF92000000FFFFULL;
    gdt[3] = 0x00CFF2000000FFFFULL;
    gdt[4] = 0x00AFFA000000FFFFULL;

    tss.iomap_base = sizeof(tss);
    tss.rsp0 = 0;
    tss.ist1 = (uintptr_t)(double_fault_stack + DOUBLE_FAULT_STACK_SIZE);

    gdt_set_tss(&gdt[5], &gdt[6]);

    struct gdt_register gdtr = {
        .limit = sizeof(gdt) - 1,
        .base = (uintptr_t)gdt
    };

    gdt_load(&gdtr);

    uint16_t tss_selector = GDT_TSS_SELECTOR;
    __asm__ volatile ("ltr %0" : : "rm"(tss_selector) : "memory");
}
