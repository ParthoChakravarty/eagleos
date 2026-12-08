#ifndef EAGLEOS_TIMER_H
#define EAGLEOS_TIMER_H

#include <stdbool.h>
#include <stdint.h>

#define TIMER_HZ 100ULL

bool timer_init(bool use_apic);
bool timer_using_apic(void);
void timer_tick(void);
uint64_t timer_get_ticks(void);
uint64_t timer_get_seconds(void);

#endif
