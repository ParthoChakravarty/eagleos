#ifndef EAGLEOS_TIMER_H
#define EAGLEOS_TIMER_H

#include <stdint.h>

#define TIMER_HZ 100ULL

void timer_init(void);
void timer_tick(void);
uint64_t timer_get_ticks(void);
uint64_t timer_get_seconds(void);

#endif
