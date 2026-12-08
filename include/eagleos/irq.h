#ifndef EAGLEOS_IRQ_H
#define EAGLEOS_IRQ_H

#include <stdbool.h>
#include <stdint.h>

#define IRQ_VECTOR_BASE        32U
#define IRQ_TIMER_VECTOR       32U
#define IRQ_KBD_VECTOR         33U
#define IRQ_COM1_VECTOR        36U
#define IRQ_MOUSE_VECTOR       44U
#define IRQ_I2C_HID_VECTOR     48U

/* SMP Inter-Processor Interrupt (IPI) vectors */
#define IRQ_IPI_TLB_VECTOR     240U
#define IRQ_IPI_RESCHED_VECTOR 241U
#define IRQ_IPI_HALT_VECTOR    242U

void irq_init(void);
void irq_set_apic_mode(bool enabled);
bool irq_is_apic_mode(void);
void irq_dispatch(uint64_t vector);

#endif
