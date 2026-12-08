#include <eagleos/spinlock.h>

void spinlock_init(spinlock_t *lock)
{
    __atomic_store_n(&lock->locked, 0U, __ATOMIC_RELAXED);
}

bool spinlock_try_acquire(spinlock_t *lock)
{
    return __atomic_exchange_n(&lock->locked, 1U, __ATOMIC_ACQUIRE) == 0U;
}

void spinlock_acquire(spinlock_t *lock)
{
    for (;;) {
        if (__atomic_exchange_n(&lock->locked, 1U, __ATOMIC_ACQUIRE) == 0U) {
            return;
        }

        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED) != 0U) {
            __asm__ volatile ("pause" ::: "memory");
        }
    }
}

void spinlock_release(spinlock_t *lock)
{
    __atomic_store_n(&lock->locked, 0U, __ATOMIC_RELEASE);
}

bool spinlock_is_locked(const spinlock_t *lock)
{
    return __atomic_load_n(&lock->locked, __ATOMIC_RELAXED) != 0U;
}

uint64_t spinlock_irq_save(spinlock_t *lock)
{
    uint64_t flags;

    __asm__ volatile (
        "pushfq\n\t"
        "popq %0\n\t"
        "cli"
        : "=r"(flags)
        :
        : "memory"
    );

    spinlock_acquire(lock);
    return flags;
}

void spinlock_irq_restore(spinlock_t *lock, uint64_t flags)
{
    spinlock_release(lock);

    if ((flags & (1ULL << 9)) != 0) {
        __asm__ volatile ("sti" ::: "memory");
    }
}
