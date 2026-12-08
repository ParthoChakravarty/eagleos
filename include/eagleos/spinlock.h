#ifndef EAGLEOS_SPINLOCK_H
#define EAGLEOS_SPINLOCK_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { 0U }

void spinlock_init(spinlock_t *lock);
void spinlock_acquire(spinlock_t *lock);
bool spinlock_try_acquire(spinlock_t *lock);
void spinlock_release(spinlock_t *lock);
bool spinlock_is_locked(const spinlock_t *lock);

uint64_t spinlock_irq_save(spinlock_t *lock);
void spinlock_irq_restore(spinlock_t *lock, uint64_t flags);

#endif
