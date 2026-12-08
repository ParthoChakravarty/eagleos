#ifndef EAGLEOS_IRQ_H
#define EAGLEOS_IRQ_H

#include <stdbool.h>
#include <stdint.h>

#define IRQ_VECTOR_BASE  32U
#define IRQ_TIMER_VECTOR 32U
#define IRQ_KBD_VECTOR   33U
#define IRQ_COM1_VECTOR  36U
#define IRQ_MOUSE_VECTOR   44U
#define IRQ_I2C_HID_VECTOR 48U

void irq_init(void);
void irq_set_apic_mode(bool enabled);
bool irq_is_apic_mode(void);
void irq_dispatch(uint64_t vector);

#endif
