#ifndef EAGLEOS_IDT_H
#define EAGLEOS_IDT_H

#include <stdint.h>

void idt_set_gate(
    uint8_t vector,
    void (*handler)(void),
    uint8_t ist_index
);

void idt_load(void);

#endif
