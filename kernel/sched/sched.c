#include <eagleos/sched.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/panic.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define KTHREAD_STACK_SIZE 16384U

struct kthread {
    uint32_t tid;
    enum kthread_state state;
    uint64_t *rsp;
    void *stack_base;
    uint64_t wake_tick;
    uint64_t ticks;
    uint64_t switches;
    uint32_t slice_remaining;
    bool joinable;
    bool is_idle;
    int joiner_slot;
    char name[SCHED_NAME_MAX];
};

extern void context_switch(uint64_t **old_rsp_ptr, uint64_t *new_rsp);
extern void kthread_trampoline(void);

static spinlock_t sched_lock = SPINLOCK_INIT;
static struct kthread threads[SCHED_MAX_THREADS];
static size_t current_slot = 0;
static size_t idle_slot = 1;
static uint32_t next_tid = 1;
static bool sched_ready = false;

static void schedule_locked(void);

static void idle_thread_main(void *arg)
{
    (void)arg;

    for (;;) {
        sched_reap_zombies();
        if (sched_has_ready_work()) {
            sched_yield();
        } else {
            __asm__ volatile ("sti\n\thlt" ::: "memory");
        }
    }
}

/* Called via kthread_trampoline on a new thread's first run. */
void kthread_bootstrap(kthread_fn_t entry, void *arg)
{
    /* Context switch entered with sched_lock held and interrupts disabled. */
    spinlock_release(&sched_lock);
    __asm__ volatile ("sti" ::: "memory");

    if (entry != NULL) {
        entry(arg);
    }

    kthread_exit();
}

static size_t pick_next_slot_locked(void)
{
    for (size_t offset = 1U; offset <= SCHED_MAX_THREADS; offset++) {
        size_t idx = (current_slot + offset) % SCHED_MAX_THREADS;
        if (idx == idle_slot) {
            continue;
        }
        if (threads[idx].state == KTHREAD_READY) {
            return idx;
        }
    }

    /* Fall back to current thread if it is still runnable (and not idle). */
    if (current_slot != idle_slot &&
        (threads[current_slot].state == KTHREAD_READY ||
         threads[current_slot].state == KTHREAD_RUNNING)) {
        return current_slot;
    }

    return idle_slot;
}

static void schedule_locked(void)
{
    size_t prev_idx = current_slot;
    struct kthread *prev = &threads[prev_idx];

    if (prev->state == KTHREAD_RUNNING) {
        prev->state = KTHREAD_READY;
    }

    size_t next_idx = pick_next_slot_locked();
    struct kthread *next = &threads[next_idx];

    next->state = KTHREAD_RUNNING;
    next->slice_remaining = SCHED_TIME_SLICE;

    if (next_idx == prev_idx) {
        return;
    }

    current_slot = next_idx;
    next->switches++;

    context_switch(&prev->rsp, next->rsp);
}

static int allocate_slot_locked(void)
{
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_UNUSED) {
            return (int)i;
        }
    }
    return -1;
}

static void setup_thread_stack(
    struct kthread *t,
    void *stack_base,
    kthread_fn_t entry,
    void *arg
)
{
    uintptr_t top = ((uintptr_t)stack_base + KTHREAD_STACK_SIZE) & ~(uintptr_t)15U;
    uint64_t *sp = (uint64_t *)top;

    /* Return-address sentinel keeps System V 16n+8 alignment at kthread_bootstrap. */
    *(--sp) = 0ULL;
    *(--sp) = (uint64_t)(uintptr_t)kthread_trampoline;

    /* Initial callee-saved frame popped by context_switch: rbp, rbx, r12..r15. */
    *(--sp) = 0ULL;                           /* rbp */
    *(--sp) = 0ULL;                           /* rbx */
    *(--sp) = (uint64_t)(uintptr_t)entry;     /* r12 -> RDI */
    *(--sp) = (uint64_t)(uintptr_t)arg;       /* r13 -> RSI */
    *(--sp) = 0ULL;                           /* r14 */
    *(--sp) = 0ULL;                           /* r15 */

    t->stack_base = stack_base;
    t->rsp = sp;
}

bool sched_init(void)
{
    if (!heap_is_initialized()) {
        return false;
    }

    spinlock_init(&sched_lock);
    memset(threads, 0, sizeof(threads));
    next_tid = 1;

    /* Slot 0 adopts the currently executing kmain/shell boot context. */
    struct kthread *boot = &threads[0];
    boot->tid = next_tid++;
    boot->state = KTHREAD_RUNNING;
    boot->rsp = NULL;
    boot->stack_base = NULL; /* Boot stack belongs to Limine. */
    boot->slice_remaining = SCHED_TIME_SLICE;
    boot->joinable = false;
    boot->is_idle = false;
    boot->joiner_slot = -1;
    strlcpy(boot->name, "kernel/shell", sizeof(boot->name));
    current_slot = 0;

    /* Slot 1 is the dedicated idle thread. */
    void *idle_stack = kmalloc(KTHREAD_STACK_SIZE);
    if (idle_stack == NULL) {
        return false;
    }

    struct kthread *idle = &threads[1];
    idle->tid = 0;
    idle->state = KTHREAD_READY;
    idle->slice_remaining = SCHED_TIME_SLICE;
    idle->joinable = false;
    idle->is_idle = true;
    idle->joiner_slot = -1;
    strlcpy(idle->name, "idle", sizeof(idle->name));
    setup_thread_stack(idle, idle_stack, idle_thread_main, NULL);
    idle_slot = 1;

    sched_ready = true;
    return true;
}

bool sched_is_initialized(void)
{
    return sched_ready;
}

void sched_reap_zombies(void)
{
    if (!sched_ready) {
        return;
    }

    for (;;) {
        void *stack_to_free = NULL;

        uint64_t flags = spinlock_irq_save(&sched_lock);
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (i == current_slot) {
                continue;
            }
            struct kthread *t = &threads[i];
            if (t->state == KTHREAD_ZOMBIE && !t->joinable) {
                stack_to_free = t->stack_base;
                memset(t, 0, sizeof(*t));
                t->state = KTHREAD_UNUSED;
                t->joiner_slot = -1;
                break;
            }
        }
        spinlock_irq_restore(&sched_lock, flags);

        if (stack_to_free == NULL) {
            break;
        }
        kfree(stack_to_free);
    }
}

int kthread_create(const char *name, kthread_fn_t entry, void *arg, bool joinable)
{
    if (!sched_ready || entry == NULL) {
        return -EINVAL;
    }

    sched_reap_zombies();

    void *stack = kmalloc(KTHREAD_STACK_SIZE);
    if (stack == NULL) {
        return -ENOMEM;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int slot = allocate_slot_locked();
    if (slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        kfree(stack);
        return -EAGAIN;
    }

    struct kthread *t = &threads[slot];
    memset(t, 0, sizeof(*t));
    t->tid = next_tid++;
    t->state = KTHREAD_READY;
    t->slice_remaining = SCHED_TIME_SLICE;
    t->joinable = joinable;
    t->is_idle = false;
    t->joiner_slot = -1;
    strlcpy(t->name, (name != NULL && name[0] != '\0') ? name : "kthread", sizeof(t->name));
    setup_thread_stack(t, stack, entry, arg);

    int tid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    return tid;
}

int kthread_join(int tid)
{
    if (!sched_ready || tid <= 0) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);

    int target_slot = -1;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state != KTHREAD_UNUSED && (int)threads[i].tid == tid) {
            target_slot = (int)i;
            break;
        }
    }

    if (target_slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        return -ESRCH;
    }

    if ((size_t)target_slot == current_slot || !threads[target_slot].joinable) {
        spinlock_irq_restore(&sched_lock, flags);
        return -EINVAL;
    }

    if (threads[target_slot].joiner_slot >= 0) {
        spinlock_irq_restore(&sched_lock, flags);
        return -EBUSY;
    }

    while (threads[target_slot].state != KTHREAD_ZOMBIE) {
        threads[target_slot].joiner_slot = (int)current_slot;
        threads[current_slot].state = KTHREAD_BLOCKED;
        schedule_locked();
    }

    void *stack_to_free = threads[target_slot].stack_base;
    memset(&threads[target_slot], 0, sizeof(struct kthread));
    threads[target_slot].state = KTHREAD_UNUSED;
    threads[target_slot].joiner_slot = -1;

    spinlock_irq_restore(&sched_lock, flags);

    if (stack_to_free != NULL) {
        kfree(stack_to_free);
    }

    return 0;
}

__attribute__((noreturn))
void kthread_exit(void)
{
    if (!sched_ready) {
        PANIC("kthread_exit called before sched_init");
    }

    (void)spinlock_irq_save(&sched_lock);

    struct kthread *cur = &threads[current_slot];
    if (cur->is_idle) {
        PANIC("Idle thread attempted to exit");
    }

    cur->state = KTHREAD_ZOMBIE;

    if (cur->joiner_slot >= 0 && (size_t)cur->joiner_slot < SCHED_MAX_THREADS) {
        struct kthread *joiner = &threads[cur->joiner_slot];
        if (joiner->state == KTHREAD_BLOCKED) {
            joiner->state = KTHREAD_READY;
        }
        cur->joiner_slot = -1;
    }

    schedule_locked();

    PANIC("Returned to exited zombie thread");
}

uint32_t sched_current_tid(void)
{
    if (!sched_ready) {
        return 0;
    }
    return threads[current_slot].tid;
}

bool sched_has_ready_work(void)
{
    if (!sched_ready) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    bool found = false;

    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (i == idle_slot || i == current_slot) {
            continue;
        }
        if (threads[i].state == KTHREAD_READY) {
            found = true;
            break;
        }
    }

    spinlock_irq_restore(&sched_lock, flags);
    return found;
}

void sched_yield(void)
{
    if (!sched_ready) {
        return;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    schedule_locked();
    spinlock_irq_restore(&sched_lock, flags);
}

void sched_sleep_ms(uint64_t milliseconds)
{
    if (!sched_ready) {
        return;
    }

    if (milliseconds == 0) {
        sched_yield();
        return;
    }

    uint64_t wait_ticks = (milliseconds * TIMER_HZ + 999ULL) / 1000ULL;
    if (wait_ticks == 0) {
        wait_ticks = 1;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint64_t now = timer_get_ticks();
    struct kthread *cur = &threads[current_slot];

    cur->wake_tick = now + wait_ticks;
    cur->state = KTHREAD_SLEEPING;
    schedule_locked();

    spinlock_irq_restore(&sched_lock, flags);
}

void sched_on_tick(void)
{
    if (!sched_ready) {
        return;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint64_t now = timer_get_ticks();

    bool woke_any = false;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_SLEEPING && now >= threads[i].wake_tick) {
            threads[i].state = KTHREAD_READY;
            woke_any = true;
        }
    }

    struct kthread *cur = &threads[current_slot];
    cur->ticks++;

    bool should_preempt = false;
    if (cur->is_idle) {
        should_preempt = woke_any;
        if (!should_preempt) {
            for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
                if (i != idle_slot && threads[i].state == KTHREAD_READY) {
                    should_preempt = true;
                    break;
                }
            }
        }
    } else {
        if (cur->slice_remaining > 0) {
            cur->slice_remaining--;
        }
        if (cur->slice_remaining == 0) {
            should_preempt = true;
        }
    }

    if (should_preempt) {
        schedule_locked();
    }

    spinlock_irq_restore(&sched_lock, flags);
}

size_t sched_snapshot(struct kthread_info *out, size_t max_entries)
{
    if (!sched_ready || out == NULL || max_entries == 0) {
        return 0;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    size_t count = 0;

    for (size_t i = 0; i < SCHED_MAX_THREADS && count < max_entries; i++) {
        if (threads[i].state == KTHREAD_UNUSED) {
            continue;
        }

        out[count].tid = threads[i].tid;
        out[count].state = threads[i].state;
        out[count].ticks = threads[i].ticks;
        out[count].switches = threads[i].switches;
        strlcpy(out[count].name, threads[i].name, sizeof(out[count].name));
        count++;
    }

    spinlock_irq_restore(&sched_lock, flags);
    return count;
}

const char *kthread_state_name(enum kthread_state state)
{
    switch (state) {
        case KTHREAD_READY:    return "READY";
        case KTHREAD_RUNNING:  return "RUNNING";
        case KTHREAD_SLEEPING: return "SLEEPING";
        case KTHREAD_BLOCKED:  return "BLOCKED";
        case KTHREAD_ZOMBIE:   return "ZOMBIE";
        default:               return "UNUSED";
    }
}
