#include <stdint.h>
#include <stddef.h>

#include <eagleos/gdt.h>

#define GDT_USER_DATA_SELECTOR 0x18
#define GDT_USER_CODE_SELECTOR 0x20
#define GDT_TSS_SELECTOR       0x28

#define DOUBLE_FAULT_STACK_SIZE 16384

/*
 * 64-bit Task State Segment.
 */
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

/*
 * GDTR structure.
 */
struct gdt_register {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

/*
 * GDT:
 *   0: Null
 *   1: Kernel code
 *   2: Kernel data
 *   3: User data
 *   4: User code
 *   5-6: TSS
 */
static uint64_t gdt[7] __attribute__((aligned(16)));

static struct tss64 tss;

/*
 * Dedicated stack for double-fault handling.
 */
static uint8_t double_fault_stack[DOUBLE_FAULT_STACK_SIZE]
    __attribute__((aligned(16)));

bool gdt_is_ist1_stack(uintptr_t address)
{
    uintptr_t start = (uintptr_t)&double_fault_stack[0];
    uintptr_t end =
        (uintptr_t)&double_fault_stack[DOUBLE_FAULT_STACK_SIZE];

    return address >= start && address < end;
}

/*
 * Implemented in gdt.S.
 */
extern void gdt_load(const struct gdt_register *gdtr);


/*
 * Build a 64-bit TSS descriptor.
 *
 * A 64-bit TSS descriptor occupies two GDT entries.
 */
static void gdt_set_tss(uint64_t *low, uint64_t *high)
{
    uintptr_t base = (uintptr_t)&tss;
    uint32_t limit = sizeof(tss) - 1;

    uint64_t descriptor = 0;

    descriptor |= (uint64_t)(limit & 0xFFFF);
    descriptor |= (uint64_t)(base & 0xFFFF) << 16;
    descriptor |= (uint64_t)((base >> 16) & 0xFF) << 32;

    /*
     * Access byte 0x89:
     * Present = 1
     * DPL = 0
     * Descriptor type = available 64-bit TSS
     */
    descriptor |= 0x89ULL << 40;

    descriptor |= (uint64_t)((limit >> 16) & 0x0F) << 48;
    descriptor |= (uint64_t)((base >> 24) & 0xFF) << 56;

    *low = descriptor;
    *high = (uint64_t)(base >> 32);
}


/*
 * Initialize EagleOS's GDT and TSS.
 */
void gdt_init(void)
{
    __asm__ volatile ("cli" ::: "memory");

    /*
     * Null descriptor.
     */
    gdt[0] = 0;

    /*
     * Kernel code:
     * Present, Ring 0, executable, readable, 64-bit.
     */
    gdt[1] = 0x00AF9A000000FFFFULL;

    /*
     * Kernel data:
     * Present, Ring 0, writable.
     */
    gdt[2] = 0x00CF92000000FFFFULL;

    /*
     * User data:
     * Present, Ring 3, writable.
     */
    gdt[3] = 0x00CFF2000000FFFFULL;

    /*
     * User code:
     * Present, Ring 3, executable, readable, 64-bit.
     */
    gdt[4] = 0x00AFFA000000FFFFULL;

    /*
     * Configure the TSS.
     */

    /*
     * No I/O permission bitmap is currently provided.
     */
    tss.iomap_base = sizeof(tss);

    /*
     * IST1 points to the top of the dedicated
     * double-fault stack.
     */
    tss.ist1 =
        (uintptr_t)(double_fault_stack + DOUBLE_FAULT_STACK_SIZE);

    /*
     * Install the 16-byte TSS descriptor.
     */
    gdt_set_tss(&gdt[5], &gdt[6]);

    struct gdt_register gdtr = {
        .limit = sizeof(gdt) - 1,
        .base = (uintptr_t)gdt
    };

    /*
     * Load the GDT and reload the segment registers.
     */
    gdt_load(&gdtr);

    /*
     * Load the TSS selector into TR.
     */
    uint16_t tss_selector = GDT_TSS_SELECTOR;

    __asm__ volatile (
        "ltr %0"
        :
        : "rm"(tss_selector)
        : "memory"
    );
}
