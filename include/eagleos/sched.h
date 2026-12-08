#ifndef EAGLEOS_SCHED_H
#define EAGLEOS_SCHED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCHED_MAX_THREADS  32U
#define SCHED_NAME_MAX     32U
#define SCHED_TIME_SLICE   5U /* 50 ms at 100 Hz */

typedef void (*kthread_fn_t)(void *arg);

enum kthread_state {
    KTHREAD_UNUSED = 0,
    KTHREAD_READY,
    KTHREAD_RUNNING,
    KTHREAD_SLEEPING,
    KTHREAD_BLOCKED,
    KTHREAD_ZOMBIE
};

struct kthread_info {
    uint32_t tid;
    enum kthread_state state;
    uint64_t ticks;
    uint64_t switches;
    char name[SCHED_NAME_MAX];
};

bool sched_init(void);
bool sched_is_initialized(void);

int kthread_create(const char *name, kthread_fn_t entry, void *arg, bool joinable);
int kthread_join(int tid);
__attribute__((noreturn)) void kthread_exit(void);

uint32_t sched_current_tid(void);
bool sched_has_ready_work(void);
void sched_yield(void);
void sched_sleep_ms(uint64_t milliseconds);
void sched_on_tick(void);
void sched_reap_zombies(void);

size_t sched_snapshot(struct kthread_info *out, size_t max_entries);
const char *kthread_state_name(enum kthread_state state);

#endif
