#ifndef EAGLEOS_IRQ_H
#define EAGLEOS_IRQ_H

#include <stdint.h>

void irq_init(void);
void irq_dispatch(uint64_t vector);

#endif
