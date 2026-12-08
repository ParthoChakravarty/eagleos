#ifndef EAGLEOS_GDT_H
#define EAGLEOS_GDT_H

#include <stdbool.h>
#include <stdint.h>

#define GDT_KERNEL_CODE_SELECTOR 0x08
#define GDT_KERNEL_DATA_SELECTOR 0x10

bool gdt_is_ist1_stack(uintptr_t address);

void gdt_init(void);

#endif
