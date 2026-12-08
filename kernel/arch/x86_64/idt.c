#include <stdint.h>
#include <stddef.h>

#include <eagleos/idt.h>
#include <eagleos/gdt.h>

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attributes;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed));

struct idt_register {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static struct idt_entry idt[256]
    __attribute__((aligned(16)));

void idt_set_gate(
    uint8_t vector,
    void (*handler)(void),
    uint8_t ist_index
) {
    uintptr_t address = (uintptr_t)handler;

    idt[vector].offset_low =
        (uint16_t)(address & 0xFFFF);

    idt[vector].selector = GDT_KERNEL_CODE_SELECTOR;

    idt[vector].ist = ist_index & 0x07;

    /*
     * Present = 1
     * DPL = 0
     * Gate type = 64-bit interrupt gate
     */
    idt[vector].type_attributes = 0x8E;

    idt[vector].offset_middle =
        (uint16_t)((address >> 16) & 0xFFFF);

    idt[vector].offset_high =
        (uint32_t)(address >> 32);

    idt[vector].reserved = 0;
}

void idt_load(void)
{
    struct idt_register idtr = {
        .limit = sizeof(idt) - 1,
        .base = (uint64_t)(uintptr_t)&idt
    };

    __asm__ volatile (
        "lidt %0"
        :
        : "m"(idtr)
        : "memory"
    );
}
