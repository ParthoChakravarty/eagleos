#ifndef EAGLEOS_LAPIC_H
#define EAGLEOS_LAPIC_H

#include <stdbool.h>
#include <stdint.h>

#define LAPIC_SPURIOUS_VECTOR 0xFFU

bool lapic_init(uint64_t madt_lapic_phys);
bool lapic_init_ap(uint8_t timer_vector, uint32_t hz, uint32_t cpu_index);
bool lapic_is_initialized(void);
bool lapic_is_x2apic(void);
uint8_t lapic_get_id(void);
uint32_t lapic_current_id(void);
uint64_t lapic_get_phys_base(void);
uint32_t lapic_get_ticks_per_10ms(void);
bool lapic_timer_init(uint8_t vector, uint32_t hz);
void lapic_send_eoi(void);
void lapic_send_ipi(uint32_t target_lapic_id, uint8_t vector);
void lapic_send_ipi_all_excl_self(uint8_t vector);

#endif
