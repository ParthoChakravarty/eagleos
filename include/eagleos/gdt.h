#ifndef EAGLEOS_GDT_H
#define EAGLEOS_GDT_H

#include <stdbool.h>
#include <stdint.h>

#define GDT_KERNEL_CODE_SELECTOR 0x08
#define GDT_KERNEL_DATA_SELECTOR 0x10
#define GDT_USER_DATA_SELECTOR   0x18
#define GDT_USER_CODE_SELECTOR   0x20
#define GDT_TSS_SELECTOR         0x28

#define GDT_USER_DATA_RPL3       (GDT_USER_DATA_SELECTOR | 0x03)
#define GDT_USER_CODE_RPL3       (GDT_USER_CODE_SELECTOR | 0x03)

bool gdt_is_ist1_stack(uintptr_t address);
void gdt_set_kernel_stack(uint64_t rsp0);
uint64_t gdt_get_kernel_stack(void);

void gdt_init(void);
void gdt_init_cpu(uint32_t cpu_index);

#endif
