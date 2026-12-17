#include <eagleos/sched.h>
#include <eagleos/console.h>
#include <eagleos/devfs.h>
#include <eagleos/shmfs.h>
#include <eagleos/framebuffer.h>
#include <eagleos/elf.h>
#include <eagleos/errno.h>
#include <eagleos/gdt.h>
#include <eagleos/heap.h>
#include <eagleos/panic.h>
#include <eagleos/pmm.h>
#include <eagleos/smp.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define IA32_FS_BASE_MSR 0xC0000100U

static inline void write_fs_base_msr(uint64_t value)
{
    uint32_t low = (uint32_t)(value & 0xFFFFFFFFU);
    uint32_t high = (uint32_t)(value >> 32);
    __asm__ volatile ("wrmsr" : : "c"(IA32_FS_BASE_MSR), "a"(low), "d"(high) : "memory");
}

#define KTHREAD_STACK_SIZE  16384U
#define USER_BRK_MAX_SPAN   (64ULL * 1024ULL * 1024ULL)
#define USER_MMAP_BASE      0x0000400000000000ULL
#define USER_MMAP_LIMIT     0x0000700000000000ULL

struct kthread {
    uint32_t tid;
    uint32_t pid;
    uint32_t ppid;
    uint32_t pgid;
    enum kthread_state state;
    int32_t on_cpu;
    uint32_t last_cpu;
    bool in_runq;
    uint32_t runq_cpu;
    int32_t rq_prev;
    int32_t rq_next;
    uint64_t *rsp;
    void *stack_base;
    uint64_t kernel_stack_top;
    uint64_t wake_tick;
    uint64_t ticks;
    uint64_t switches;
    uint32_t slice_remaining;
    bool joinable;
    bool is_idle;
    bool is_user;
    bool is_thread_leader;
    bool waiting_console;
    bool waiting_i2c_hid;
    bool waiting_child;
    bool waiting_futex;
    bool futex_timed_out;
    uint64_t futex_key;
    int wait_target_pid;
    int exit_code;
    uint64_t pending_signals;
    uint64_t ignored_signals;
    uint64_t blocked_signals;
    uint64_t user_entry_rip;
    uint64_t user_initial_rsp;
    uint64_t user_fs_base;
    struct syscall_frame fork_frame;
    struct vmm_address_space *addr_space;
    struct vfs_fd_table *fd_table;
    char cwd[VFS_PATH_MAX];
    char name[SCHED_NAME_MAX];
    uint8_t fpu_state[512] __attribute__((aligned(16)));
};

extern void context_switch(uint64_t **old_rsp_ptr, uint64_t *new_rsp);
extern void kthread_trampoline(void);
extern void enter_usermode(uint64_t user_rip, uint64_t user_rsp) __attribute__((noreturn));
extern void fork_child_return(const struct syscall_frame *frame) __attribute__((noreturn));
extern void fpu_save_state(void *buf512);
extern void fpu_restore_state(const void *buf512);

struct cpu_runq {
    int32_t head;
    int32_t tail;
    uint32_t count;
};

static spinlock_t sched_lock = SPINLOCK_INIT;
static struct kthread threads[SCHED_MAX_THREADS] __attribute__((aligned(16)));
static struct cpu_runq cpu_rqs[SMP_MAX_CPUS];
static uint8_t default_fpu_state[512] __attribute__((aligned(16)));
static uint32_t next_tid = 1;
static volatile uint32_t console_wake_seq = 0;
static volatile uint32_t i2c_hid_wake_seq = 0;
static volatile bool sched_smp_enabled = false;
static bool sched_ready = false;

static uint32_t schedule_locked(void);

static inline size_t cur_slot(void)
{
    int32_t s = smp_current_slot();
    return (s >= 0 && (size_t)s < SCHED_MAX_THREADS) ? (size_t)s : 0U;
}

static inline struct kthread *cur_thread(void)
{
    return &threads[cur_slot()];
}



static void sched_kick_cpus(uint32_t cpu_mask)
{
    if (cpu_mask == 0U || !__atomic_load_n(&sched_smp_enabled, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint32_t me = smp_current_cpu_index();
    size_t det = smp_detected_count();
    if (det > SMP_MAX_CPUS) { det = SMP_MAX_CPUS; }
    for (uint32_t c = 0U; c < (uint32_t)det; c++) {
        if (c != me && (cpu_mask & (1U << c)) != 0U && smp_cpu_is_online(c)) {
            smp_send_resched_ipi(c);
        }
    }
}

static void rq_init_all(void)
{
    for (uint32_t c = 0U; c < SMP_MAX_CPUS; c++) {
        cpu_rqs[c].head  = -1;
        cpu_rqs[c].tail  = -1;
        cpu_rqs[c].count = 0U;
    }
}

static void rq_push_locked(uint32_t cpu, size_t slot)
{
    if (cpu >= SMP_MAX_CPUS || slot >= SCHED_MAX_THREADS) { return; }
    struct kthread *t = &threads[slot];
    if (t->is_idle || t->in_runq || t->on_cpu >= 0) { return; }

    struct cpu_runq *rq = &cpu_rqs[cpu];
    t->rq_prev  = rq->tail;
    t->rq_next  = -1;
    t->in_runq  = true;
    t->runq_cpu = cpu;

    if (rq->tail >= 0) {
        threads[rq->tail].rq_next = (int32_t)slot;
    } else {
        rq->head = (int32_t)slot;
    }
    rq->tail = (int32_t)slot;
    rq->count++;
}

static void rq_remove_locked(size_t slot)
{
    if (slot >= SCHED_MAX_THREADS) { return; }
    struct kthread *t = &threads[slot];
    if (!t->in_runq) { return; }

    struct cpu_runq *rq = &cpu_rqs[t->runq_cpu];
    if (t->rq_prev >= 0) {
        threads[t->rq_prev].rq_next = t->rq_next;
    } else {
        rq->head = t->rq_next;
    }
    if (t->rq_next >= 0) {
        threads[t->rq_next].rq_prev = t->rq_prev;
    } else {
        rq->tail = t->rq_prev;
    }
    if (rq->count > 0U) { rq->count--; }
    t->in_runq = false;
    t->rq_prev = -1;
    t->rq_next = -1;
}

static int32_t rq_pop_locked(uint32_t cpu)
{
    if (cpu >= SMP_MAX_CPUS) { return -1; }
    struct cpu_runq *rq = &cpu_rqs[cpu];
    int32_t slot = rq->head;
    if (slot < 0) { return -1; }
    rq_remove_locked((size_t)slot);
    return slot;
}

static bool cpu_is_currently_idle_locked(uint32_t cpu_idx)
{
    struct cpu_local *cl = smp_cpu_by_index(cpu_idx);
    if (cl == NULL || !smp_cpu_is_online(cpu_idx)) { return false; }
    return (cl->idle_slot >= 0) && (cl->current_slot == cl->idle_slot);
}

static uint32_t rr_idle_cursor = 0U;

static uint32_t enqueue_thread_locked(size_t slot)
{
    if (slot >= SCHED_MAX_THREADS) { return 0U; }
    struct kthread *t = &threads[slot];
    if (t->is_idle || t->in_runq || t->on_cpu >= 0) { return 0U; }

    if (!__atomic_load_n(&sched_smp_enabled, __ATOMIC_ACQUIRE) || smp_online_count() <= 1U) {
        rq_push_locked(0U, slot);
        return 0U;
    }

    uint32_t me = smp_current_cpu_index();
    uint32_t det = (uint32_t)smp_detected_count();
    if (det > SMP_MAX_CPUS) { det = SMP_MAX_CPUS; }

    /* 1. Round-robin across idle peer CPUs so periodic wakeups & IPIs balance evenly */
    uint32_t target = 0U;
    bool found_idle = false;
    uint32_t start = rr_idle_cursor % det;
    for (uint32_t off = 0U; off < det; off++) {
        uint32_t c = (start + off) % det;
        if (c != me && cpu_is_currently_idle_locked(c)) {
            target = c;
            found_idle = true;
            rr_idle_cursor = (c + 1U) % det;
            break;
        }
    }
    if (!found_idle && cpu_is_currently_idle_locked(me)) {
        target = me;
        found_idle = true;
    }

    if (found_idle) {
        rq_push_locked(target, slot);
        return (target != me) ? (1U << target) : 0U;
    }

    /* 2. All CPUs busy: place on the shortest online runqueue (tie-break: last_cpu affinity) */
    uint32_t best = (t->last_cpu < det && smp_cpu_is_online(t->last_cpu)) ? t->last_cpu : 0U;
    uint32_t best_cnt = cpu_rqs[best].count;
    for (uint32_t c = 0U; c < det; c++) {
        if (!smp_cpu_is_online(c)) { continue; }
        if (cpu_rqs[c].count < best_cnt) {
            best = c;
            best_cnt = cpu_rqs[c].count;
        }
    }
    rq_push_locked(best, slot);
    return 0U;
}

static uint32_t make_ready_locked(size_t slot)
{
    threads[slot].state = KTHREAD_READY;
    return enqueue_thread_locked(slot);
}

static void addr_space_ref(struct vmm_address_space *space)
{
    if (space != NULL) {
        __atomic_add_fetch(&space->refcount, 1U, __ATOMIC_RELAXED);
    }
}

static void addr_space_unref(struct vmm_address_space *space)
{
    if (space == NULL) { return; }
    if (__atomic_sub_fetch(&space->refcount, 1U, __ATOMIC_ACQ_REL) == 0U) {
        (void)vmm_destroy_address_space(space, true);
        kfree(space);
    }
}

static void fd_table_ref(struct vfs_fd_table *fds)
{
    if (fds != NULL) {
        __atomic_add_fetch(&fds->refcount, 1U, __ATOMIC_RELAXED);
    }
}

static void fd_table_unref(struct vfs_fd_table *fds)
{
    if (fds == NULL) { return; }
    if (__atomic_sub_fetch(&fds->refcount, 1U, __ATOMIC_ACQ_REL) == 0U) {
        vfs_fd_table_destroy(fds);
        kfree(fds);
    }
}

static uint32_t sched_finish_switch_locked(void)
{
    struct cpu_local *cpu = smp_current_cpu();
    int32_t prev_idx = cpu->prev_slot;
    if (prev_idx < 0) { return 0U; }
    cpu->prev_slot = -1;

    struct kthread *prev = &threads[prev_idx];
    prev->on_cpu = -1;
    if (prev->state == KTHREAD_READY && !prev->is_idle) {
        return enqueue_thread_locked((size_t)prev_idx);
    }
    return 0U;
}

static void idle_thread_main(void *arg)
{
    (void)arg;
    for (;;) {
        if (smp_is_bsp()) {
            sched_reap_zombies();
        }
        __asm__ volatile ("cli" ::: "memory");
        if (sched_has_ready_work()) {
            __asm__ volatile ("sti" ::: "memory");
            sched_yield();
        } else {
            __asm__ volatile ("sti\n\thlt" ::: "memory");
        }
    }
}

static void user_process_entry(void *arg)
{
    (void)arg;
    __asm__ volatile ("cli" ::: "memory");
    struct kthread *cur = cur_thread();
    gdt_set_kernel_stack(cur->kernel_stack_top);
    syscall_set_kernel_stack(cur->kernel_stack_top);
    vmm_switch_address_space(cur->addr_space);
    write_fs_base_msr(cur->user_fs_base);
    fpu_restore_state(cur->fpu_state);
    enter_usermode(cur->user_entry_rip, cur->user_initial_rsp);
}

static void fork_child_entry(void *arg)
{
    (void)arg;
    __asm__ volatile ("cli" ::: "memory");
    struct kthread *cur = cur_thread();
    gdt_set_kernel_stack(cur->kernel_stack_top);
    syscall_set_kernel_stack(cur->kernel_stack_top);
    vmm_switch_address_space(cur->addr_space);
    write_fs_base_msr(cur->user_fs_base);
    fpu_restore_state(cur->fpu_state);
    fork_child_return(&cur->fork_frame);
}

void kthread_bootstrap(kthread_fn_t entry, void *arg)
{
    uint32_t kick = sched_finish_switch_locked();
    spinlock_release(&sched_lock);
    __asm__ volatile ("sti" ::: "memory");
    sched_kick_cpus(kick);
    if (entry != NULL) { entry(arg); }
    sched_exit_current(0);
}

static size_t pick_next_slot_locked(uint32_t cpu_idx, size_t prev_idx)
{
    int32_t my_idle = smp_current_idle_slot();
    size_t idle_idx = (my_idle >= 0 && (size_t)my_idle < SCHED_MAX_THREADS) ? (size_t)my_idle : 1U;

    if (cpu_idx > 0U && !__atomic_load_n(&sched_smp_enabled, __ATOMIC_ACQUIRE)) {
        return idle_idx;
    }

    int32_t picked = rq_pop_locked(cpu_idx);
    if (picked >= 0) { return (size_t)picked; }

    uint32_t det = (uint32_t)smp_detected_count();
    if (det > SMP_MAX_CPUS) { det = SMP_MAX_CPUS; }
    uint32_t donor = cpu_idx;
    uint32_t max_q = 0U;
    for (uint32_t c = 0U; c < det; c++) {
        if (c != cpu_idx && cpu_rqs[c].count > max_q) {
            max_q = cpu_rqs[c].count;
            donor = c;
        }
    }
    if (max_q > 0U) {
        picked = rq_pop_locked(donor);
        if (picked >= 0) { return (size_t)picked; }
    }

    if (!threads[prev_idx].is_idle && threads[prev_idx].state == KTHREAD_READY) {
        return prev_idx;
    }

    return idle_idx;
}

static void activate_thread_hw_state(struct kthread *prev, const struct kthread *next)
{
    if (prev->is_user) {
        fpu_save_state(prev->fpu_state);
    }

    if (next->kernel_stack_top != 0) {
        gdt_set_kernel_stack(next->kernel_stack_top);
        syscall_set_kernel_stack(next->kernel_stack_top);
    }

    const struct vmm_address_space *target =
        (next->addr_space != NULL) ? next->addr_space : vmm_kernel_space();
    if (target != NULL) {
        vmm_switch_address_space(target);
    }

    if (next->is_user) {
        write_fs_base_msr(next->user_fs_base);
        fpu_restore_state(next->fpu_state);
    } else {
        write_fs_base_msr(0ULL);
    }
}

static uint32_t schedule_locked(void)
{
    struct cpu_local *cpu = smp_current_cpu();
    uint32_t cpu_idx = cpu->cpu_index;
    size_t prev_idx = (size_t)cpu->current_slot;
    struct kthread *prev = &threads[prev_idx];

    if (prev->state == KTHREAD_RUNNING) {
        prev->state = KTHREAD_READY;
    }

    size_t next_idx = pick_next_slot_locked(cpu_idx, prev_idx);
    struct kthread *next = &threads[next_idx];
    next->state = KTHREAD_RUNNING;
    next->slice_remaining = SCHED_TIME_SLICE;

    if (next_idx == prev_idx) {
        return 0U;
    }

    cpu->prev_slot = (int32_t)prev_idx;
    cpu->current_slot = (int32_t)next_idx;
    next->on_cpu = (int32_t)cpu_idx;
    next->last_cpu = cpu_idx;
    next->switches++;
    smp_account_switch();

    activate_thread_hw_state(prev, next);
    context_switch(&prev->rsp, next->rsp);
    return sched_finish_switch_locked();
}

static int allocate_slot_locked(void)
{
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_UNUSED) { return (int)i; }
    }
    return -1;
}

static void init_thread_slot_defaults(struct kthread *t)
{
    memset(t, 0, sizeof(*t));
    t->on_cpu  = -1;
    t->rq_prev = -1;
    t->rq_next = -1;
}

static void setup_thread_stack(struct kthread *t, void *stack_base, kthread_fn_t entry, void *arg)
{
    uintptr_t top = ((uintptr_t)stack_base + KTHREAD_STACK_SIZE) & ~(uintptr_t)15U;
    uint64_t *sp = (uint64_t *)top;
    *(--sp) = 0ULL;
    *(--sp) = (uint64_t)(uintptr_t)kthread_trampoline;
    *(--sp) = 0ULL;
    *(--sp) = 0ULL;
    *(--sp) = (uint64_t)(uintptr_t)entry;
    *(--sp) = (uint64_t)(uintptr_t)arg;
    *(--sp) = 0ULL;
    *(--sp) = 0ULL;

    t->stack_base = stack_base;
    t->kernel_stack_top = (uint64_t)top;
    t->rsp = sp;
}

bool sched_init(void)
{
    if (!heap_is_initialized()) { return false; }

    spinlock_init(&sched_lock);
    memset(threads, 0, sizeof(threads));
    for (size_t i = 0U; i < SCHED_MAX_THREADS; i++) {
        threads[i].on_cpu  = -1;
        threads[i].rq_prev = -1;
        threads[i].rq_next = -1;
    }
    rq_init_all();
    fpu_save_state(default_fpu_state);

    next_tid = 1;
    console_wake_seq = 0;
    __atomic_store_n(&sched_smp_enabled, false, __ATOMIC_RELEASE);

    struct kthread *boot = &threads[0];
    boot->tid = 0;
    boot->ppid = 0;
    boot->state = KTHREAD_RUNNING;
    boot->on_cpu = 0;
    boot->last_cpu = 0;
    boot->slice_remaining = SCHED_TIME_SLICE;
    strlcpy(boot->cwd, "/", sizeof(boot->cwd));
    strlcpy(boot->name, "kernel", sizeof(boot->name));

    void *idle_stack = kmalloc(KTHREAD_STACK_SIZE);
    if (idle_stack == NULL) { return false; }

    struct kthread *idle = &threads[1];
    idle->tid = 0;
    idle->ppid = 0;
    idle->state = KTHREAD_READY;
    idle->on_cpu = -1;
    idle->last_cpu = 0;
    idle->slice_remaining = SCHED_TIME_SLICE;
    idle->is_idle = true;
    strlcpy(idle->cwd, "/", sizeof(idle->cwd));
    strlcpy(idle->name, "idle/0", sizeof(idle->name));
    setup_thread_stack(idle, idle_stack, idle_thread_main, NULL);

    struct cpu_local *bsp = smp_current_cpu();
    bsp->current_slot = 0;
    bsp->idle_slot    = 1;
    bsp->prev_slot    = -1;

    sched_ready = true;
    return true;
}

void sched_ap_register(uint32_t cpu_index)
{
    if (!sched_ready || cpu_index == 0U || cpu_index >= SMP_MAX_CPUS) { return; }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int slot = allocate_slot_locked();
    if (slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        PANIC("No thread slot for AP idle thread");
    }

    struct kthread *idle = &threads[slot];
    init_thread_slot_defaults(idle);
    idle->tid             = 0U;
    idle->pid             = 0U;
    idle->ppid            = 0U;
    idle->state           = KTHREAD_RUNNING;
    idle->on_cpu          = (int32_t)cpu_index;
    idle->last_cpu        = cpu_index;
    idle->slice_remaining = SCHED_TIME_SLICE;
    idle->is_idle         = true;
    idle->stack_base      = NULL;
    strlcpy(idle->cwd, "/", sizeof(idle->cwd));
    strlcpy(idle->name, "idle/0", sizeof(idle->name));
    if (cpu_index < 10U) {
        idle->name[5] = (char)('0' + (char)cpu_index);
    } else {
        idle->name[5] = '1';
        idle->name[6] = (char)('0' + (char)(cpu_index - 10U));
        idle->name[7] = '\0';
    }

    struct cpu_local *ap = smp_current_cpu();
    ap->current_slot = (int32_t)slot;
    ap->idle_slot    = (int32_t)slot;
    ap->prev_slot    = -1;
    spinlock_irq_restore(&sched_lock, flags);
}

__attribute__((noreturn)) void sched_ap_enter(void)
{
    __asm__ volatile ("sti" ::: "memory");
    idle_thread_main(NULL);
    for (;;) { __asm__ volatile ("cli; hlt" ::: "memory"); }
}

void sched_enable_smp(void)
{
    if (!sched_ready || smp_online_count() <= 1U) { return; }
    __atomic_store_n(&sched_smp_enabled, true, __ATOMIC_RELEASE);
    uint32_t det = (uint32_t)smp_detected_count();
    if (det > SMP_MAX_CPUS) { det = SMP_MAX_CPUS; }
    uint32_t mask = 0U;
    for (uint32_t c = 1U; c < det; c++) {
        if (smp_cpu_is_online(c)) { mask |= (1U << c); }
    }
    sched_kick_cpus(mask);
}

bool sched_is_smp_enabled(void)
{
    return __atomic_load_n(&sched_smp_enabled, __ATOMIC_ACQUIRE);
}

void sched_on_resched_ipi(void)
{
    if (!sched_ready || !__atomic_load_n(&sched_smp_enabled, __ATOMIC_ACQUIRE)) { return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint32_t kick = 0U;
    if (cur_thread()->is_idle) {
        uint32_t me = smp_current_cpu_index();
        bool work = (cpu_rqs[me].count > 0U);
        if (!work) {
            uint32_t det = (uint32_t)smp_detected_count();
            if (det > SMP_MAX_CPUS) { det = SMP_MAX_CPUS; }
            for (uint32_t c = 0U; c < det; c++) {
                if (cpu_rqs[c].count > 0U) { work = true; break; }
            }
        }
        if (work) {
            kick = schedule_locked();
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
}

bool sched_is_initialized(void) { return sched_ready; }

void sched_reap_zombies(void)
{
    if (!sched_ready) { return; }
    for (;;) {
        void *stack_to_free = NULL;
        uint64_t flags = spinlock_irq_save(&sched_lock);
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            struct kthread *t = &threads[i];
            if (t->state == KTHREAD_ZOMBIE && !t->joinable && t->on_cpu < 0 && !t->in_runq) {
                stack_to_free = t->stack_base;
                init_thread_slot_defaults(t);
                t->state = KTHREAD_UNUSED;
                break;
            }
        }
        spinlock_irq_restore(&sched_lock, flags);
        if (stack_to_free == NULL) { break; }
        kfree(stack_to_free);
    }
}

int kthread_create(const char *name, kthread_fn_t entry, void *arg, bool joinable)
{
    if (!sched_ready || entry == NULL) { return -EINVAL; }
    sched_reap_zombies();

    void *stack = kmalloc(KTHREAD_STACK_SIZE);
    if (stack == NULL) { return -ENOMEM; }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int slot = allocate_slot_locked();
    if (slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        kfree(stack);
        return -EAGAIN;
    }

    struct kthread *t = &threads[slot];
    init_thread_slot_defaults(t);
    t->tid = next_tid++;
    t->pid = t->tid;
    t->ppid = cur_thread()->pid;
    t->pgid = t->pid;
    t->last_cpu = smp_current_cpu_index();
    t->is_thread_leader = true;
    t->slice_remaining = SCHED_TIME_SLICE;
    t->joinable = joinable;
    strlcpy(t->cwd, "/", sizeof(t->cwd));
    strlcpy(t->name, (name != NULL && name[0] != '\0') ? name : "kthread", sizeof(t->name));
    setup_thread_stack(t, stack, entry, arg);

    uint32_t kick = make_ready_locked((size_t)slot);
    int tid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
    return tid;
}

static const char *basename_of(const char *path)
{
    if (path == NULL || path[0] == '\0') { return "user"; }
    const char *last = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' && p[1] != '\0') { last = p + 1; }
    }
    return last;
}

int process_spawn(const char *cwd, const char *path, const char *const *argv, size_t argc,
                  const char *const *envp, size_t envc)
{
    if (!sched_ready || path == NULL || path[0] == '\0') { return -EINVAL; }
    sched_reap_zombies();

    const char *effective_cwd = (cwd != NULL && cwd[0] == '/') ? cwd : "/";
    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(effective_cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    struct vmm_address_space *space =
        (struct vmm_address_space *)kcalloc(1U, sizeof(struct vmm_address_space));
    if (space == NULL) { return -ENOMEM; }
    if (!vmm_create_address_space(space)) { kfree(space); return -ENOMEM; }

    const char *fallback_argv[1] = { normalized };
    const char *const *use_argv = (argv != NULL && argc > 0) ? argv : fallback_argv;
    size_t use_argc = (argv != NULL && argc > 0) ? argc : 1U;

    struct elf_load_result loaded;
    rc = elf_load_from_vfs(effective_cwd, normalized, use_argv, use_argc, envp, envc, space, &loaded);
    if (rc < 0) {
        (void)vmm_destroy_address_space(space, true);
        kfree(space);
        return rc;
    }

    struct vfs_fd_table *fds = (struct vfs_fd_table *)kcalloc(1U, sizeof(struct vfs_fd_table));
    if (fds == NULL) {
        (void)vmm_destroy_address_space(space, true);
        kfree(space);
        return -ENOMEM;
    }
    vfs_fd_table_init(fds);
    if (!vfs_fd_table_attach_stdio(fds, console_get_vnode())) {
        kfree(fds);
        (void)vmm_destroy_address_space(space, true);
        kfree(space);
        return -ENOMEM;
    }

    void *kstack = kmalloc(KTHREAD_STACK_SIZE);
    if (kstack == NULL) {
        vfs_fd_table_destroy(fds);
        kfree(fds);
        (void)vmm_destroy_address_space(space, true);
        kfree(space);
        return -ENOMEM;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int slot = allocate_slot_locked();
    if (slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        kfree(kstack);
        vfs_fd_table_destroy(fds);
        kfree(fds);
        (void)vmm_destroy_address_space(space, true);
        kfree(space);
        return -EAGAIN;
    }

    struct kthread *t = &threads[slot];
    init_thread_slot_defaults(t);
    space->brk_base = loaded.brk_start;
    space->brk_end = loaded.brk_start;
    space->mmap_next = USER_MMAP_BASE;
    t->tid = next_tid++;
    t->pid = t->tid;
    t->ppid = cur_thread()->pid;
    t->pgid = t->pid;
    t->last_cpu = smp_current_cpu_index();
    t->slice_remaining = SCHED_TIME_SLICE;
    t->joinable = true;
    t->is_user = true;
    t->is_thread_leader = true;
    t->user_entry_rip = loaded.entry_rip;
    t->user_initial_rsp = loaded.user_rsp;
    t->addr_space = space;
    t->fd_table = fds;
    memcpy(t->fpu_state, default_fpu_state, sizeof(t->fpu_state));
    strlcpy(t->cwd, effective_cwd, sizeof(t->cwd));
    strlcpy(t->name, basename_of(normalized), sizeof(t->name));
    setup_thread_stack(t, kstack, user_process_entry, NULL);

    uint32_t kick = make_ready_locked((size_t)slot);
    int pid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
    return pid;
}

int process_fork(const struct syscall_frame *parent_frame)
{
    if (!sched_ready || parent_frame == NULL || !cur_thread()->is_user) {
        return -EINVAL;
    }

    sched_reap_zombies();

    struct kthread *parent = cur_thread();

    __asm__ volatile ("cli" ::: "memory");
    fpu_save_state(parent->fpu_state);
    __asm__ volatile ("sti" ::: "memory");

    struct vmm_address_space *child_space =
        (struct vmm_address_space *)kcalloc(1U, sizeof(struct vmm_address_space));
    if (child_space == NULL) { return -ENOMEM; }

    vmm_mm_lock(parent->addr_space);
    bool cloned = vmm_clone_address_space_cow(child_space, parent->addr_space);
    vmm_mm_unlock(parent->addr_space);
    if (!cloned) {
        kfree(child_space);
        return -ENOMEM;
    }

    struct vfs_fd_table *child_fds =
        (struct vfs_fd_table *)kcalloc(1U, sizeof(struct vfs_fd_table));
    if (child_fds == NULL) {
        (void)vmm_destroy_address_space(child_space, true);
        kfree(child_space);
        return -ENOMEM;
    }
    if (!vfs_fd_table_clone(child_fds, parent->fd_table)) {
        kfree(child_fds);
        (void)vmm_destroy_address_space(child_space, true);
        kfree(child_space);
        return -ENOMEM;
    }

    void *kstack = kmalloc(KTHREAD_STACK_SIZE);
    if (kstack == NULL) {
        vfs_fd_table_destroy(child_fds);
        kfree(child_fds);
        (void)vmm_destroy_address_space(child_space, true);
        kfree(child_space);
        return -ENOMEM;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int slot = allocate_slot_locked();
    if (slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        kfree(kstack);
        vfs_fd_table_destroy(child_fds);
        kfree(child_fds);
        (void)vmm_destroy_address_space(child_space, true);
        kfree(child_space);
        return -EAGAIN;
    }

    struct kthread *child = &threads[slot];
    init_thread_slot_defaults(child);
    child->tid = next_tid++;
    child->pid = child->tid;
    child->ppid = parent->pid;
    child->pgid = parent->pgid;
    child->last_cpu = smp_current_cpu_index();
    child->slice_remaining = SCHED_TIME_SLICE;
    child->joinable = true;
    child->is_user = true;
    child->is_thread_leader = true;
    child->ignored_signals = parent->ignored_signals;
    child->blocked_signals = parent->blocked_signals;
    child->user_fs_base = parent->user_fs_base;
    child->fork_frame = *parent_frame;
    child->addr_space = child_space;
    child->fd_table = child_fds;
    memcpy(child->fpu_state, parent->fpu_state, sizeof(child->fpu_state));
    strlcpy(child->cwd, parent->cwd, sizeof(child->cwd));
    strlcpy(child->name, parent->name, sizeof(child->name));
    setup_thread_stack(child, kstack, fork_child_entry, NULL);

    uint32_t kick = make_ready_locked((size_t)slot);
    int child_pid = (int)child->tid;
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
    return child_pid;
}

int process_execve(const char *path, const char *const *argv, size_t argc,
                   const char *const *envp, size_t envc, void *free_before_jump)
{
    if (!sched_ready || path == NULL || path[0] == '\0' || !threads[cur_slot()].is_user) {
        return -EINVAL;
    }

    struct kthread *cur = &threads[cur_slot()];

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cur->cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    struct vmm_address_space *new_space =
        (struct vmm_address_space *)kcalloc(1U, sizeof(struct vmm_address_space));
    if (new_space == NULL) { return -ENOMEM; }
    if (!vmm_create_address_space(new_space)) { kfree(new_space); return -ENOMEM; }

    const char *fallback_argv[1] = { normalized };
    const char *const *use_argv = (argv != NULL && argc > 0) ? argv : fallback_argv;
    size_t use_argc = (argv != NULL && argc > 0) ? argc : 1U;

    struct elf_load_result loaded;
    rc = elf_load_from_vfs(cur->cwd, normalized, use_argv, use_argc, envp, envc, new_space, &loaded);
    if (rc < 0) {
        (void)vmm_destroy_address_space(new_space, true);
        kfree(new_space);
        return rc;
    }

    /* Commit: switch to new address space and drop ref to the old one. */
    new_space->brk_base = loaded.brk_start;
    new_space->brk_end = loaded.brk_start;
    new_space->mmap_next = USER_MMAP_BASE;

    __asm__ volatile ("cli" ::: "memory");
    struct vmm_address_space *old_space = cur->addr_space;
    cur->addr_space = new_space;
    cur->user_entry_rip = loaded.entry_rip;
    cur->user_initial_rsp = loaded.user_rsp;
    cur->user_fs_base = 0ULL;
    cur->pending_signals = 0;
    memcpy(cur->fpu_state, default_fpu_state, sizeof(cur->fpu_state));
    strlcpy(cur->name, basename_of(normalized), sizeof(cur->name));
    vmm_switch_address_space(new_space);
    __asm__ volatile ("sti" ::: "memory");

    addr_space_unref(old_space);
    if (cur->fd_table != NULL) { vfs_close_cloexec(cur->fd_table); }
    if (free_before_jump != NULL) { kfree(free_before_jump); }

    __asm__ volatile ("cli" ::: "memory");
    gdt_set_kernel_stack(cur->kernel_stack_top);
    syscall_set_kernel_stack(cur->kernel_stack_top);
    write_fs_base_msr(0ULL);
    fpu_restore_state(cur->fpu_state);
    enter_usermode(loaded.entry_rip, loaded.user_rsp);
}

int process_waitpid(int pid, int *status_out, uint32_t wait_flags)
{
    if (!sched_ready || (pid == 0 || pid < -1)) { return -EINVAL; }

    size_t my_slot = cur_slot();
    uint32_t my_pid = threads[my_slot].pid;

    for (;;) {
        uint64_t flags = spinlock_irq_save(&sched_lock);

        int zombie_slot = -1;
        bool has_matching_child = false;

        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (i == my_slot || threads[i].state == KTHREAD_UNUSED || !threads[i].joinable) {
                continue;
            }

            bool match = false;
            if (pid == -1) {
                match = (threads[i].ppid == my_pid && threads[i].is_thread_leader);
            } else {
                match = ((int)threads[i].pid == pid && threads[i].is_thread_leader);
            }

            if (!match) { continue; }
            has_matching_child = true;
            if (threads[i].state == KTHREAD_ZOMBIE && threads[i].on_cpu < 0 && !threads[i].in_runq) {
                zombie_slot = (int)i;
                break;
            }
        }

        if (zombie_slot >= 0) {
            int reaped_pid = (int)threads[zombie_slot].pid;
            int exit_code = threads[zombie_slot].exit_code;
            void *stack_to_free = threads[zombie_slot].stack_base;
            init_thread_slot_defaults(&threads[zombie_slot]);
            threads[zombie_slot].state = KTHREAD_UNUSED;
            spinlock_irq_restore(&sched_lock, flags);

            if (stack_to_free != NULL) { kfree(stack_to_free); }
            if (status_out != NULL) { *status_out = exit_code; }
            return reaped_pid;
        }

        if (!has_matching_child) {
            spinlock_irq_restore(&sched_lock, flags);
            return -ECHILD;
        }

        if ((wait_flags & EAGLEOS_WNOHANG) != 0U) {
            spinlock_irq_restore(&sched_lock, flags);
            return 0;
        }

        if (sched_has_pending_fatal_signal()) {
            spinlock_irq_restore(&sched_lock, flags);
            return -EINTR;
        }

        threads[my_slot].waiting_child = true;
        threads[my_slot].wait_target_pid = pid;
        threads[my_slot].state = KTHREAD_BLOCKED;
        uint32_t kick = schedule_locked();
        spinlock_irq_restore(&sched_lock, flags);
        sched_kick_cpus(kick);
    }
}

int kthread_join(int tid)
{
    int rc = process_waitpid(tid, NULL, 0U);
    if (rc == -ECHILD) { return -ESRCH; }
    return (rc > 0) ? 0 : rc;
}

int process_clone_thread(uint64_t entry_rip, uint64_t user_rsp, uint64_t fs_base)
{
    if (!sched_ready || !threads[cur_slot()].is_user ||
        entry_rip == 0 || entry_rip >= 0x0000800000000000ULL ||
        user_rsp == 0 || user_rsp >= 0x0000800000000000ULL ||
        fs_base >= 0x0000800000000000ULL) {
        return -EINVAL;
    }

    sched_reap_zombies();

    struct kthread *parent = &threads[cur_slot()];
    void *kstack = kmalloc(KTHREAD_STACK_SIZE);
    if (kstack == NULL) { return -ENOMEM; }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int slot = allocate_slot_locked();
    if (slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        kfree(kstack);
        return -EAGAIN;
    }

    addr_space_ref(parent->addr_space);
    fd_table_ref(parent->fd_table);

    struct kthread *t = &threads[slot];
    init_thread_slot_defaults(t);
    t->tid = next_tid++;
    t->pid = parent->pid;
    t->ppid = parent->ppid;
    t->pgid = parent->pgid;
    t->last_cpu = smp_current_cpu_index();
    t->slice_remaining = SCHED_TIME_SLICE;
    t->joinable = false;
    t->is_user = true;
    t->is_thread_leader = false;
    t->ignored_signals = parent->ignored_signals;
    t->blocked_signals = parent->blocked_signals;
    t->user_entry_rip = entry_rip;
    t->user_initial_rsp = user_rsp;
    t->user_fs_base = fs_base;
    t->addr_space = parent->addr_space;
    t->fd_table = parent->fd_table;
    memcpy(t->fpu_state, default_fpu_state, sizeof(t->fpu_state));
    strlcpy(t->cwd, parent->cwd, sizeof(t->cwd));
    strlcpy(t->name, parent->name, sizeof(t->name));
    setup_thread_stack(t, kstack, user_process_entry, NULL);

    uint32_t kick = make_ready_locked((size_t)slot);
    int child_tid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
    return child_tid;
}

__attribute__((noreturn))
void sched_exit_thread(void)
{
    if (!sched_ready) { PANIC("sched_exit_thread called before sched_init"); }

    struct kthread *cur = &threads[cur_slot()];
    if (cur->is_idle) { PANIC("Idle thread attempted to exit"); }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    bool siblings_alive = false;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (i != cur_slot() &&
            threads[i].state != KTHREAD_UNUSED &&
            threads[i].state != KTHREAD_ZOMBIE &&
            threads[i].is_user &&
            threads[i].pid == cur->pid) {
            siblings_alive = true;
            break;
        }
    }
    spinlock_irq_restore(&sched_lock, flags);

    if (!siblings_alive) {
        sched_exit_current(0);
    }

    struct vmm_address_space *space = cur->addr_space;
    struct vfs_fd_table *fds = cur->fd_table;
    cur->addr_space = NULL;
    cur->fd_table = NULL;

    vmm_switch_address_space(vmm_kernel_space());
    addr_space_unref(space);
    fd_table_unref(fds);

    (void)spinlock_irq_save(&sched_lock);
    cur->joinable = false;
    cur->exit_code = 0;
    cur->state = KTHREAD_ZOMBIE;
    schedule_locked();
    PANIC("Returned to exited worker thread");
}

__attribute__((noreturn))
void sched_exit_current(int exit_code)
{
    if (!sched_ready) { PANIC("sched_exit_current called before sched_init"); }

    struct kthread *cur = &threads[cur_slot()];
    if (cur->is_idle) { PANIC("Idle thread attempted to exit"); }

    uint32_t dying_pid = cur->pid;
    uint32_t parent_pid = cur->ppid;
    if (cur->is_user && dying_pid != 0U) {
        console_on_process_exit(dying_pid);
    }

    struct vmm_address_space *spaces_to_drop[SCHED_MAX_THREADS];
    struct vfs_fd_table *fds_to_drop[SCHED_MAX_THREADS];
    size_t drop_count = 0;

    size_t my_slot = cur_slot();
    if (cur->is_user && dying_pid != 0U) {
        for (uint32_t wait_try = 0U; wait_try < 200U; wait_try++) {
            bool any_running_sibling = false;
            uint32_t kill_kick = 0U;
            uint64_t flags = spinlock_irq_save(&sched_lock);
            for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
                if (i == my_slot || threads[i].state == KTHREAD_UNUSED ||
                    threads[i].state == KTHREAD_ZOMBIE ||
                    !threads[i].is_user || threads[i].pid != dying_pid) {
                    continue;
                }
                if (threads[i].on_cpu >= 0) {
                    threads[i].pending_signals |= (1ULL << (uint32_t)(SIGKILL - 1));
                    kill_kick |= (1U << (uint32_t)threads[i].on_cpu);
                    any_running_sibling = true;
                    continue;
                }
                rq_remove_locked(i);
                if (threads[i].addr_space != NULL || threads[i].fd_table != NULL) {
                    spaces_to_drop[drop_count] = threads[i].addr_space;
                    fds_to_drop[drop_count] = threads[i].fd_table;
                    drop_count++;
                    threads[i].addr_space = NULL;
                    threads[i].fd_table = NULL;
                }
                threads[i].waiting_console = false;
                threads[i].waiting_child = false;
                threads[i].waiting_futex = false;
                threads[i].joinable = false;
                threads[i].is_thread_leader = false;
                threads[i].state = KTHREAD_ZOMBIE;
            }
            spinlock_irq_restore(&sched_lock, flags);
            sched_kick_cpus(kill_kick);
            if (!any_running_sibling) { break; }
            sched_yield();
        }
    }

    struct vmm_address_space *my_space = cur->addr_space;
    struct vfs_fd_table *my_fds = cur->fd_table;
    cur->addr_space = NULL;
    cur->fd_table = NULL;

    vmm_switch_address_space(vmm_kernel_space());
    for (size_t i = 0; i < drop_count; i++) {
        addr_space_unref(spaces_to_drop[i]);
        fd_table_unref(fds_to_drop[i]);
    }
    addr_space_unref(my_space);
    fd_table_unref(my_fds);

    (void)spinlock_irq_save(&sched_lock);

    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state != KTHREAD_UNUSED && threads[i].ppid == dying_pid) {
            threads[i].ppid = 1U;
        }
    }

    cur->is_thread_leader = true;
    cur->joinable = (cur->is_user || cur->joinable);
    cur->exit_code = exit_code;
    cur->state = KTHREAD_ZOMBIE;

    uint32_t wake_kick = 0U;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_BLOCKED && threads[i].waiting_child) {
            int want = threads[i].wait_target_pid;
            if ((want == -1 && threads[i].pid == parent_pid) ||
                (want == (int)dying_pid)) {
                threads[i].waiting_child = false;
                wake_kick |= make_ready_locked(i);
            }
        }
    }
    sched_kick_cpus(wake_kick);

    (void)schedule_locked();
    PANIC("Returned to exited zombie thread");
}

__attribute__((noreturn))
void kthread_exit(void) { sched_exit_current(0); }

int sched_futex_wait(uint64_t user_addr, int expected, uint64_t timeout_ms, bool has_timeout)
{
    if (!sched_ready || !threads[cur_slot()].is_user ||
        user_addr == 0 || (user_addr & 3ULL) != 0ULL) {
        return -EINVAL;
    }

    struct kthread *cur = &threads[cur_slot()];
    if (!vmm_check_user_range(cur->addr_space, user_addr, sizeof(int), false)) {
        return -EFAULT;
    }

    uint64_t phys_key = 0;
    if (!vmm_translate(cur->addr_space, user_addr, &phys_key)) {
        return -EFAULT;
    }

    uint64_t deadline = 0;
    if (has_timeout) {
        uint64_t ticks = (timeout_ms * TIMER_HZ + 999ULL) / 1000ULL;
        if (timeout_ms > 0ULL && ticks == 0ULL) { ticks = 1ULL; }
        deadline = timer_get_ticks() + ticks;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int actual = __atomic_load_n((const volatile int *)(uintptr_t)user_addr, __ATOMIC_SEQ_CST);
    if (actual != expected) {
        spinlock_irq_restore(&sched_lock, flags);
        return -EAGAIN;
    }
    if (has_timeout && timeout_ms == 0ULL) {
        spinlock_irq_restore(&sched_lock, flags);
        return -ETIMEDOUT;
    }

    cur->futex_key = phys_key;
    cur->waiting_futex = true;
    cur->futex_timed_out = false;
    cur->wake_tick = has_timeout ? deadline : 0ULL;
    cur->state = KTHREAD_BLOCKED;
    uint32_t kick = schedule_locked();

    bool timed_out = cur->futex_timed_out;
    cur->waiting_futex = false;
    cur->futex_timed_out = false;
    cur->futex_key = 0ULL;
    cur->wake_tick = 0ULL;
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);

    if (timed_out) { return -ETIMEDOUT; }
    if (sched_has_pending_fatal_signal()) { return -EINTR; }
    return 0;
}

int sched_futex_wake(uint64_t user_addr, int max_wake)
{
    if (!sched_ready || !threads[cur_slot()].is_user ||
        user_addr == 0 || (user_addr & 3ULL) != 0ULL) {
        return -EINVAL;
    }
    if (max_wake <= 0) { return 0; }

    struct kthread *cur = &threads[cur_slot()];
    uint64_t phys_key = 0;
    if (!vmm_translate(cur->addr_space, user_addr, &phys_key)) {
        return 0;
    }

    int woke = 0;
    uint32_t kick = 0U;
    uint64_t flags = spinlock_irq_save(&sched_lock);
    for (size_t i = 0; i < SCHED_MAX_THREADS && woke < max_wake; i++) {
        if (threads[i].state == KTHREAD_BLOCKED &&
            threads[i].waiting_futex &&
            threads[i].futex_key == phys_key) {
            threads[i].waiting_futex = false;
            threads[i].futex_timed_out = false;
            threads[i].wake_tick = 0ULL;
            kick |= make_ready_locked(i);
            woke++;
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
    return woke;
}

static int64_t process_brk_locked(struct kthread *cur, uint64_t new_brk)
{
    struct vmm_address_space *space = cur->addr_space;

    if (new_brk == 0) {
        return (int64_t)space->brk_end;
    }
    if (new_brk < space->brk_base || new_brk > space->brk_base + USER_BRK_MAX_SPAN) {
        return (int64_t)space->brk_end;
    }

    uint64_t old_page_end = (space->brk_end + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
    uint64_t new_page_end = (new_brk + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);

    if (new_page_end > old_page_end) {
        for (uint64_t va = old_page_end; va < new_page_end; va += VMM_PAGE_SIZE) {
            void *page = pmm_alloc_page();
            if (page == NULL) {
                for (uint64_t u = old_page_end; u < va; u += VMM_PAGE_SIZE) {
                    uint64_t phys = 0;
                    if (vmm_unmap_page_in(cur->addr_space, u, &phys)) {
                        (void)pmm_free_page(pmm_phys_to_virt(phys));
                    }
                }
                return (int64_t)space->brk_end;
            }
            uint64_t phys = pmm_virt_to_phys(page);
            if (!vmm_map_page_in(cur->addr_space, va, phys,
                                 VMM_FLAG_WRITABLE | VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE)) {
                (void)pmm_free_page(page);
                for (uint64_t u = old_page_end; u < va; u += VMM_PAGE_SIZE) {
                    uint64_t old_p = 0;
                    if (vmm_unmap_page_in(cur->addr_space, u, &old_p)) {
                        (void)pmm_free_page(pmm_phys_to_virt(old_p));
                    }
                }
                return (int64_t)space->brk_end;
            }
        }
    } else if (new_page_end < old_page_end) {
        for (uint64_t va = new_page_end; va < old_page_end; va += VMM_PAGE_SIZE) {
            uint64_t phys = 0;
            if (vmm_unmap_page_in(cur->addr_space, va, &phys)) {
                void *pv = pmm_phys_to_virt(phys);
                if (pv != NULL) { (void)pmm_free_page(pv); }
            }
        }
    }

    space->brk_end = new_brk;
    return (int64_t)space->brk_end;
}

int64_t process_brk(uint64_t new_brk)
{
    if (!sched_ready || !cur_thread()->is_user || cur_thread()->addr_space == NULL) {
        return -EINVAL;
    }
    struct kthread *cur = cur_thread();
    vmm_mm_lock(cur->addr_space);
    int64_t rc = process_brk_locked(cur, new_brk);
    vmm_mm_unlock(cur->addr_space);
    return rc;
}

static int64_t process_mmap_locked(struct kthread *cur, uint64_t addr, size_t len,
                                   uint32_t prot, uint32_t flags, int fd, int64_t offset)
{
    uint64_t aligned_len = ((uint64_t)len + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
    if (aligned_len == 0 || aligned_len > (128ULL * 1024ULL * 1024ULL)) {
        return -ENOMEM;
    }

    bool is_anon   = (flags & EAGLEOS_MAP_ANONYMOUS) != 0U;
    bool is_shared = (flags & EAGLEOS_MAP_SHARED) != 0U;
    bool is_fb = false;
    bool is_shm_shared = false;
    struct vfs_node *file_node = NULL;
    uint64_t fb_phys_base = 0ULL;

    if (!is_anon) {
        if (fd < 0 || offset < 0 || ((uint64_t)offset & (VMM_PAGE_SIZE - 1ULL)) != 0) {
            return -EINVAL;
        }
        struct vfs_file *f = vfs_fd_get_file(cur->fd_table, fd);
        if (f == NULL) { return -EBADF; }
        bool fb_node = (f->node != NULL) && devfs_is_fb_node(f->node);
        bool shm_f = (f->node != NULL) && shmfs_is_file_node(f->node) && is_shared;
        enum vfs_node_type ntype = (f->node != NULL) ? f->node->type : VFS_TYPE_FILE;
        if (f->node != NULL && (shm_f || (!fb_node && ntype == VFS_TYPE_FILE))) {
            vfs_node_ref(f->node);
            file_node = f->node;
        }
        vfs_file_put(f);

        if (fb_node) {
            uint64_t fb_size = framebuffer_get_size_bytes();
            uint64_t fb_aligned = (fb_size + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
            fb_phys_base = framebuffer_get_phys_base();
            if (!framebuffer_is_initialized() || fb_phys_base == 0ULL || fb_aligned == 0ULL) {
                return -ENODEV;
            }
            if ((uint64_t)offset > fb_aligned || aligned_len > fb_aligned - (uint64_t)offset) {
                return -EINVAL;
            }
            is_fb = true;
        } else if (shm_f) {
            uint64_t shm_aligned = (file_node->size + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
            if (shm_aligned == 0ULL || (uint64_t)offset > shm_aligned ||
                aligned_len > shm_aligned - (uint64_t)offset) {
                vfs_node_unref(file_node);
                return -EINVAL;
            }
            is_shm_shared = true;
        } else if (ntype != VFS_TYPE_FILE || file_node == NULL) {
            if (file_node != NULL) { vfs_node_unref(file_node); }
            return -ENODEV;
        }
    }

    uint64_t base;
    if ((flags & EAGLEOS_MAP_FIXED) != 0U) {
        if (addr == 0 || (addr & (VMM_PAGE_SIZE - 1ULL)) != 0 ||
            addr >= 0x00007F0000000000ULL || aligned_len > 0x00007F0000000000ULL - addr) {
            if (file_node != NULL) { vfs_node_unref(file_node); }
            return -EINVAL;
        }
        base = addr;
        vmm_vma_remove_range_locked(cur->addr_space, base, base + aligned_len);
        for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
            uint64_t old_phys = 0;
            if (vmm_unmap_page_in(cur->addr_space, base + off, &old_phys) && old_phys != 0ULL) {
                void *pv = pmm_phys_to_virt(old_phys);
                if (pv != NULL) { (void)pmm_free_page(pv); }
            }
        }
    } else {
        base = cur->addr_space->mmap_next;
    }

    if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > USER_MMAP_LIMIT) {
        if (file_node != NULL) { vfs_node_unref(file_node); }
        return -ENOMEM;
    }

    uint32_t vma_prot = ((prot & EAGLEOS_PROT_READ)  != 0U ? VMA_PROT_READ  : 0U) |
                        ((prot & EAGLEOS_PROT_WRITE) != 0U ? VMA_PROT_WRITE : 0U) |
                        ((prot & EAGLEOS_PROT_EXEC)  != 0U ? VMA_PROT_EXEC  : 0U);

    uint64_t vmm_flags = (vma_prot != 0U) ? VMM_FLAG_USER : 0ULL;
    if ((prot & EAGLEOS_PROT_WRITE) != 0U) { vmm_flags |= VMM_FLAG_WRITABLE; }
    if ((prot & EAGLEOS_PROT_EXEC) == 0U)  { vmm_flags |= VMM_FLAG_NO_EXECUTE; }
    if (is_shared)                         { vmm_flags |= VMM_FLAG_SHARED; }

    /* 1. Direct VRAM device mapping (/dev/fb0) — eager */
    if (is_fb) {
        uint64_t fb_flags = vmm_flags | VMM_FLAG_USER | VMM_FLAG_SHARED | VMM_FLAG_DEVICE | VMM_FLAG_WRITE_THROUGH;
        for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
            uint64_t phys = fb_phys_base + (uint64_t)offset + off;
            if (!vmm_map_page_in(cur->addr_space, base + off, phys, fb_flags)) {
                for (uint64_t u = 0; u < off; u += VMM_PAGE_SIZE) {
                    (void)vmm_unmap_page_in(cur->addr_space, base + u, NULL);
                }
                return -ENOMEM;
            }
        }
        (void)vmm_vma_add_locked(cur->addr_space, base, base + aligned_len, vma_prot,
                                 VMA_FLAG_DEVICE | VMA_FLAG_SHARED, NULL, (uint64_t)offset, aligned_len);
        if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > cur->addr_space->mmap_next) {
            cur->addr_space->mmap_next = base + aligned_len;
        }
        return (int64_t)base;
    }

    /* 2. Cross-process zero-copy /dev/shm mapping — eager */
    if (is_shm_shared) {
        uint64_t shm_flags = vmm_flags | VMM_FLAG_USER | VMM_FLAG_SHARED;
        size_t base_pg = (size_t)((uint64_t)offset / VMM_PAGE_SIZE);
        for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
            uint64_t phys = 0ULL;
            size_t pg_idx = base_pg + (size_t)(off / VMM_PAGE_SIZE);
            if (!shmfs_get_page_phys(file_node, pg_idx, &phys) ||
                !vmm_map_page_in(cur->addr_space, base + off, phys, shm_flags)) {
                if (phys != 0ULL) {
                    void *pv = pmm_phys_to_virt(phys);
                    if (pv != NULL) { (void)pmm_free_page(pv); }
                }
                for (uint64_t u = 0; u < off; u += VMM_PAGE_SIZE) {
                    uint64_t old_p = 0ULL;
                    if (vmm_unmap_page_in(cur->addr_space, base + u, &old_p) && old_p != 0ULL) {
                        void *pv = pmm_phys_to_virt(old_p);
                        if (pv != NULL) { (void)pmm_free_page(pv); }
                    }
                }
                vfs_node_unref(file_node);
                return -ENOMEM;
            }
        }
        (void)vmm_vma_add_locked(cur->addr_space, base, base + aligned_len, vma_prot,
                                 VMA_FLAG_SHM | VMA_FLAG_SHARED, NULL, (uint64_t)offset, aligned_len);
        vfs_node_unref(file_node);
        if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > cur->addr_space->mmap_next) {
            cur->addr_space->mmap_next = base + aligned_len;
        }
        return (int64_t)base;
    }

    /* 3. Demand-paged MAP_PRIVATE anonymous & file-backed mappings (zero upfront PMM pages!) */
    if (!is_shared) {
        uint32_t vma_flags = is_anon ? VMA_FLAG_ANON : VMA_FLAG_FILE;
        uint64_t flen = is_anon ? 0ULL : (uint64_t)len;
        bool added = vmm_vma_add_locked(cur->addr_space, base, base + aligned_len, vma_prot,
                                        vma_flags, is_anon ? NULL : file_node,
                                        is_anon ? 0ULL : (uint64_t)offset, flen);
        if (file_node != NULL) { vfs_node_unref(file_node); }
        if (!added) { return -ENOMEM; }
        if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > cur->addr_space->mmap_next) {
            cur->addr_space->mmap_next = base + aligned_len;
        }
        return (int64_t)base;
    }

    /* 4. Eager MAP_SHARED (anonymous fork-shared or regular file) */
    for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
        void *page = pmm_alloc_page();
        if (page == NULL) {
            for (uint64_t u = 0; u < off; u += VMM_PAGE_SIZE) {
                uint64_t phys = 0;
                if (vmm_unmap_page_in(cur->addr_space, base + u, &phys) && phys != 0ULL) {
                    (void)pmm_free_page(pmm_phys_to_virt(phys));
                }
            }
            if (file_node != NULL) { vfs_node_unref(file_node); }
            return -ENOMEM;
        }

        if (!is_anon && off < (uint64_t)len && file_node != NULL &&
            file_node->ops != NULL && file_node->ops->read != NULL) {
            size_t want = (size_t)VMM_PAGE_SIZE;
            if (off + want > (uint64_t)len) { want = (size_t)((uint64_t)len - off); }
            (void)file_node->ops->read(file_node, (uint64_t)offset + off, page, want);
        }

        uint64_t phys = pmm_virt_to_phys(page);
        if (!vmm_map_page_in(cur->addr_space, base + off, phys, vmm_flags)) {
            (void)pmm_free_page(page);
            for (uint64_t u = 0; u < off; u += VMM_PAGE_SIZE) {
                uint64_t old_p = 0;
                if (vmm_unmap_page_in(cur->addr_space, base + u, &old_p) && old_p != 0ULL) {
                    (void)pmm_free_page(pmm_phys_to_virt(old_p));
                }
            }
            if (file_node != NULL) { vfs_node_unref(file_node); }
            return -ENOMEM;
        }
    }

    (void)vmm_vma_add_locked(cur->addr_space, base, base + aligned_len, vma_prot,
                             (is_anon ? VMA_FLAG_ANON : VMA_FLAG_FILE) | VMA_FLAG_SHARED,
                             NULL, is_anon ? 0ULL : (uint64_t)offset, is_anon ? 0ULL : (uint64_t)len);
    if (file_node != NULL) { vfs_node_unref(file_node); }

    if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > cur->addr_space->mmap_next) {
        cur->addr_space->mmap_next = base + aligned_len;
    }
    return (int64_t)base;
}

int64_t process_mmap(uint64_t addr, size_t len, uint32_t prot, uint32_t flags, int fd, int64_t offset)
{
    if (!sched_ready || !cur_thread()->is_user || cur_thread()->addr_space == NULL || len == 0) {
        return -EINVAL;
    }
    struct kthread *cur = cur_thread();
    vmm_mm_lock(cur->addr_space);
    int64_t rc = process_mmap_locked(cur, addr, len, prot, flags, fd, offset);
    vmm_mm_unlock(cur->addr_space);
    return rc;
}

int process_mprotect(uint64_t addr, size_t len, uint32_t prot)
{
    if (!sched_ready || !cur_thread()->is_user || cur_thread()->addr_space == NULL ||
        len == 0 || (addr & (VMM_PAGE_SIZE - 1ULL)) != 0) {
        return -EINVAL;
    }
    struct kthread *cur = cur_thread();
    bool readable   = (prot & EAGLEOS_PROT_READ)  != 0U;
    bool writable   = (prot & EAGLEOS_PROT_WRITE) != 0U;
    bool executable = (prot & EAGLEOS_PROT_EXEC)  != 0U;
    vmm_mm_lock(cur->addr_space);
    bool ok = vmm_protect_range(cur->addr_space, addr, len, readable, writable, executable);
    vmm_mm_unlock(cur->addr_space);
    return ok ? 0 : -ENOMEM;
}

int sched_set_fs_base(uint64_t fs_base)
{
    if (!sched_ready || !cur_thread()->is_user) { return -EINVAL; }
    if (fs_base >= 0x0000800000000000ULL) { return -EINVAL; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    cur_thread()->user_fs_base = fs_base;
    write_fs_base_msr(fs_base);
    spinlock_irq_restore(&sched_lock, flags);
    return 0;
}

uint64_t sched_get_fs_base(void)
{
    if (!sched_ready || !cur_thread()->is_user) { return 0ULL; }
    return cur_thread()->user_fs_base;
}

int process_munmap(uint64_t addr, size_t len)
{
    if (!sched_ready || !cur_thread()->is_user || cur_thread()->addr_space == NULL ||
        len == 0 || (addr & (VMM_PAGE_SIZE - 1ULL)) != 0 ||
        addr < VMM_PAGE_SIZE || addr >= 0x00007F0000000000ULL) {
        return -EINVAL;
    }

    struct kthread *cur = cur_thread();
    uint64_t aligned_len = ((uint64_t)len + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
    if (aligned_len > 0x00007F0000000000ULL - addr) { return -EINVAL; }

    vmm_mm_lock(cur->addr_space);
    vmm_vma_remove_range_locked(cur->addr_space, addr, addr + aligned_len);
    for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
        uint64_t phys = 0;
        if (vmm_unmap_page_in(cur->addr_space, addr + off, &phys) && phys != 0ULL) {
            void *pv = pmm_phys_to_virt(phys);
            if (pv != NULL) { (void)pmm_free_page(pv); }
        }
    }
    vmm_mm_unlock(cur->addr_space);
    return 0;
}

static inline uint64_t sig_bit(int sig)
{
    return 1ULL << (uint32_t)(sig - 1);
}

static inline uint64_t uncatchable_mask(void)
{
    return sig_bit(SIGKILL) | sig_bit(SIGSTOP);
}

static uint32_t deliver_signal_locked(size_t slot, int sig)
{
    struct kthread *t = &threads[slot];
    uint64_t bit = sig_bit(sig);
    if (sig != SIGKILL && (t->ignored_signals & bit) != 0ULL) {
        return 0U;
    }
    t->pending_signals |= bit;
    if ((sig == SIGKILL || (t->blocked_signals & bit) == 0ULL) &&
        (t->state == KTHREAD_SLEEPING || t->state == KTHREAD_BLOCKED)) {
        t->waiting_console = false;
        t->waiting_child = false;
        t->waiting_futex = false;
        return make_ready_locked(slot);
    }
    return 0U;
}

int sched_send_signal(int pid, int sig)
{
    if (!sched_ready || sig < 0 || sig > 64) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    size_t my_slot = cur_slot();
    struct kthread *cur = &threads[my_slot];
    bool matched = false;
    uint32_t kick = 0U;

    if (pid > 0) {
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (threads[i].state != KTHREAD_UNUSED &&
                threads[i].state != KTHREAD_ZOMBIE &&
                threads[i].is_user &&
                ((int)threads[i].pid == pid || (int)threads[i].tid == pid)) {
                matched = true;
                if (sig > 0) { kick |= deliver_signal_locked(i, sig); }
                break;
            }
        }
    } else if (pid == 0) {
        uint32_t target_pgid = cur->pgid;
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (threads[i].state != KTHREAD_UNUSED &&
                threads[i].state != KTHREAD_ZOMBIE &&
                threads[i].is_user &&
                threads[i].pgid == target_pgid) {
                matched = true;
                if (sig > 0) { kick |= deliver_signal_locked(i, sig); }
            }
        }
    } else if (pid < -1) {
        uint32_t target_pgid = (uint32_t)(-pid);
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (threads[i].state != KTHREAD_UNUSED &&
                threads[i].state != KTHREAD_ZOMBIE &&
                threads[i].is_user &&
                threads[i].pgid == target_pgid) {
                matched = true;
                if (sig > 0) { kick |= deliver_signal_locked(i, sig); }
            }
        }
    } else {
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (threads[i].state != KTHREAD_UNUSED &&
                threads[i].state != KTHREAD_ZOMBIE &&
                threads[i].is_user &&
                threads[i].tid > 1U &&
                i != my_slot) {
                matched = true;
                if (sig > 0) { kick |= deliver_signal_locked(i, sig); }
            }
        }
    }

    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
    return matched ? 0 : -ESRCH;
}

int sched_set_sigaction(int sig, uint64_t handler)
{
    if (!sched_ready || sig < 1 || sig > 64 || sig == SIGKILL || sig == SIGSTOP) {
        return -EINVAL;
    }
    if (handler != SIG_DFL && handler != SIG_IGN) {
        return -ENOTSUP;
    }

    uint64_t bit = sig_bit(sig);
    uint64_t flags = spinlock_irq_save(&sched_lock);
    if (handler == SIG_IGN) {
        threads[cur_slot()].ignored_signals |= bit;
        threads[cur_slot()].pending_signals &= ~bit;
    } else {
        threads[cur_slot()].ignored_signals &= ~bit;
    }
    spinlock_irq_restore(&sched_lock, flags);
    return 0;
}

int sched_sigprocmask(int how, const uint64_t *new_mask, uint64_t *old_mask)
{
    if (!sched_ready || !threads[cur_slot()].is_user) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    struct kthread *cur = &threads[cur_slot()];

    if (old_mask != NULL) {
        *old_mask = cur->blocked_signals;
    }

    if (new_mask != NULL) {
        uint64_t m = *new_mask;
        if (how == EAGLEOS_SIG_BLOCK) {
            cur->blocked_signals |= m;
        } else if (how == EAGLEOS_SIG_UNBLOCK) {
            cur->blocked_signals &= ~m;
        } else if (how == EAGLEOS_SIG_SETMASK) {
            cur->blocked_signals = m;
        } else {
            spinlock_irq_restore(&sched_lock, flags);
            return -EINVAL;
        }
        cur->blocked_signals &= ~uncatchable_mask();
    }

    spinlock_irq_restore(&sched_lock, flags);
    return 0;
}

int sched_setpgid(int pid, int pgid)
{
    if (!sched_ready || !threads[cur_slot()].is_user || pid < 0 || pgid < 0) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    struct kthread *cur = &threads[cur_slot()];
    uint32_t target_pid = (pid == 0) ? cur->tid : (uint32_t)pid;
    uint32_t target_pgid = (pgid == 0) ? target_pid : (uint32_t)pgid;

    struct kthread *target = NULL;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state != KTHREAD_UNUSED &&
            threads[i].state != KTHREAD_ZOMBIE &&
            threads[i].is_user &&
            threads[i].tid == target_pid) {
            target = &threads[i];
            break;
        }
    }

    if (target == NULL) {
        spinlock_irq_restore(&sched_lock, flags);
        return -ESRCH;
    }

    if (target->tid != cur->tid && target->ppid != cur->tid) {
        spinlock_irq_restore(&sched_lock, flags);
        return -EPERM;
    }

    target->pgid = target_pgid;
    spinlock_irq_restore(&sched_lock, flags);
    return 0;
}

int sched_getpgid(int pid)
{
    if (!sched_ready || !threads[cur_slot()].is_user || pid < 0) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint32_t target_pid = (pid == 0) ? threads[cur_slot()].tid : (uint32_t)pid;

    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state != KTHREAD_UNUSED &&
            threads[i].state != KTHREAD_ZOMBIE &&
            threads[i].is_user &&
            threads[i].tid == target_pid) {
            int pg = (int)threads[i].pgid;
            spinlock_irq_restore(&sched_lock, flags);
            return pg;
        }
    }

    spinlock_irq_restore(&sched_lock, flags);
    return -ESRCH;
}

static uint64_t fatal_signal_mask(uint64_t pending, uint64_t ignored, uint64_t blocked)
{
    /* SIGCHLD and SIGCONT are benign by default; SIGKILL can never be ignored or blocked. */
    uint64_t suppressed = (ignored | blocked) & ~sig_bit(SIGKILL);
    uint64_t active = pending & ~suppressed;
    active &= ~(sig_bit(SIGCHLD) | sig_bit(SIGCONT) | sig_bit(SIGWINCH));
    return active;
}

bool sched_has_pending_fatal_signal(void)
{
    if (!sched_ready || !threads[cur_slot()].is_user) { return false; }
    struct kthread *cur = &threads[cur_slot()];
    return fatal_signal_mask(cur->pending_signals, cur->ignored_signals, cur->blocked_signals) != 0ULL;
}

void sched_check_pending_signals(void)
{
    if (!sched_ready || !threads[cur_slot()].is_user) { return; }
    struct kthread *cur = &threads[cur_slot()];
    uint64_t active = fatal_signal_mask(cur->pending_signals, cur->ignored_signals, cur->blocked_signals);
    if (active == 0ULL) { return; }

    for (int sig = 1; sig <= 64; sig++) {
        uint64_t bit = sig_bit(sig);
        if ((active & bit) != 0ULL) {
            cur->pending_signals &= ~bit;
            if (sig == SIGINT && !console_is_graphics_mode()) {
                console_write("^C\n");
            }
            sched_exit_current(128 + sig);
        }
    }
}

uint32_t sched_current_pid(void) { return sched_ready ? threads[cur_slot()].pid : 0; }
uint32_t sched_current_tid(void) { return sched_ready ? threads[cur_slot()].tid : 0; }
uint32_t sched_current_ppid(void) { return sched_ready ? threads[cur_slot()].ppid : 0; }
const char *sched_current_name(void) { return sched_ready ? threads[cur_slot()].name : "kernel"; }
bool sched_current_is_user(void) { return sched_ready && threads[cur_slot()].is_user; }

struct vmm_address_space *sched_current_address_space(void)
{
    if (!sched_ready) { return vmm_kernel_space(); }
    return (threads[cur_slot()].addr_space != NULL)
               ? threads[cur_slot()].addr_space : vmm_kernel_space();
}

struct vfs_fd_table *sched_current_fd_table(void)
{
    if (!sched_ready) { return vfs_kernel_fd_table(); }
    return (threads[cur_slot()].fd_table != NULL)
               ? threads[cur_slot()].fd_table : vfs_kernel_fd_table();
}

const char *sched_current_cwd(void)
{
    if (!sched_ready || threads[cur_slot()].cwd[0] == '\0') { return "/"; }
    return threads[cur_slot()].cwd;
}

int sched_set_current_cwd(const char *path)
{
    if (!sched_ready || path == NULL || path[0] == '\0') { return -EINVAL; }
    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(sched_current_cwd(), path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    struct vfs_stat st;
    rc = vfs_stat("/", normalized, &st);
    if (rc < 0) { return rc; }
    if (st.st_type != VFS_TYPE_DIR) { return -ENOTDIR; }

    strlcpy(threads[cur_slot()].cwd, normalized, sizeof(threads[cur_slot()].cwd));
    return 0;
}

bool sched_has_ready_work(void)
{
    if (!sched_ready) { return false; }
    uint32_t me = smp_current_cpu_index();
    if (me > 0U && !__atomic_load_n(&sched_smp_enabled, __ATOMIC_ACQUIRE)) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    bool found = (cpu_rqs[me].count > 0U);
    if (!found) {
        uint32_t det = (uint32_t)smp_detected_count();
        if (det > SMP_MAX_CPUS) { det = SMP_MAX_CPUS; }
        for (uint32_t c = 0U; c < det; c++) {
            if (cpu_rqs[c].count > 0U) { found = true; break; }
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
    return found;
}

void sched_yield(void)
{
    if (!sched_ready) { return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint32_t kick = schedule_locked();
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
}

void sched_sleep_ms(uint64_t milliseconds)
{
    if (!sched_ready) { return; }
    if (milliseconds == 0) { sched_yield(); return; }

    uint64_t wait_ticks = (milliseconds * TIMER_HZ + 999ULL) / 1000ULL;
    if (wait_ticks == 0) { wait_ticks = 1; }

    uint64_t target_tick = timer_get_ticks() + wait_ticks;

    for (;;) {
        if (sched_has_pending_fatal_signal()) {
            return;
        }
        uint64_t flags = spinlock_irq_save(&sched_lock);
        if (timer_get_ticks() >= target_tick) {
            spinlock_irq_restore(&sched_lock, flags);
            return;
        }
        struct kthread *cur = cur_thread();
        cur->wake_tick = target_tick;
        cur->state = KTHREAD_SLEEPING;
        uint32_t kick = schedule_locked();
        spinlock_irq_restore(&sched_lock, flags);
        sched_kick_cpus(kick);
    }
}

void sched_wait_console_timeout(uint64_t deadline_tick, bool has_deadline)
{
    if (!sched_ready) { __asm__ volatile ("sti\n\thlt" ::: "memory"); return; }

    uint32_t seq_before = __atomic_load_n(&console_wake_seq, __ATOMIC_ACQUIRE);
    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint32_t kick = 0U;
    if (__atomic_load_n(&console_wake_seq, __ATOMIC_ACQUIRE) == seq_before &&
        !sched_has_pending_fatal_signal() &&
        (!has_deadline || timer_get_ticks() < deadline_tick)) {
        struct kthread *cur = cur_thread();
        cur->waiting_console = true;
        cur->wake_tick = has_deadline ? deadline_tick : 0ULL;
        cur->state = KTHREAD_BLOCKED;
        kick = schedule_locked();
        cur->waiting_console = false;
        cur->wake_tick = 0ULL;
    }
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
}

void sched_wait_console(void)
{
    sched_wait_console_timeout(0ULL, false);
}

void sched_wait_i2c_hid_timeout(const volatile uint32_t *pending_flag, uint64_t deadline_tick, bool has_deadline)
{
    if (!sched_ready) { __asm__ volatile ("sti\n\thlt" ::: "memory"); return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint32_t kick = 0U;
    bool still_idle = (pending_flag == NULL) ||
                      (__atomic_load_n(pending_flag, __ATOMIC_ACQUIRE) == 0U);
    if (still_idle &&
        !sched_has_pending_fatal_signal() &&
        (!has_deadline || timer_get_ticks() < deadline_tick)) {
        struct kthread *cur = cur_thread();
        cur->waiting_i2c_hid = true;
        cur->wake_tick = has_deadline ? deadline_tick : 0ULL;
        cur->state = KTHREAD_BLOCKED;
        kick = schedule_locked();
        cur->waiting_i2c_hid = false;
        cur->wake_tick = 0ULL;
    }
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
}

void sched_wait_i2c_hid(const volatile uint32_t *pending_flag)
{
    sched_wait_i2c_hid_timeout(pending_flag, 0ULL, false);
}

void sched_wake_i2c_hid(void)
{
    if (!sched_ready) { return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    __atomic_add_fetch(&i2c_hid_wake_seq, 1U, __ATOMIC_RELEASE);
    uint32_t kick = 0U;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_BLOCKED && threads[i].waiting_i2c_hid) {
            threads[i].waiting_i2c_hid = false;
            threads[i].wake_tick = 0ULL;
            kick |= make_ready_locked(i);
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
}

void sched_wake_console(void)
{
    if (!sched_ready) { return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    __atomic_add_fetch(&console_wake_seq, 1U, __ATOMIC_RELEASE);
    uint32_t kick = 0U;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_BLOCKED && threads[i].waiting_console) {
            threads[i].waiting_console = false;
            threads[i].wake_tick = 0ULL;
            kick |= make_ready_locked(i);
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
}

void sched_on_tick(void)
{
    if (!sched_ready) { return; }
    bool is_bsp = smp_is_bsp();
    uint32_t me = smp_current_cpu_index();
    if (!is_bsp && !__atomic_load_n(&sched_smp_enabled, __ATOMIC_ACQUIRE)) {
        smp_account_tick(true);
        return;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint32_t kick = 0U;
    bool woke_any = false;

    if (is_bsp) {
        uint64_t now = timer_get_ticks();
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (threads[i].state == KTHREAD_SLEEPING && now >= threads[i].wake_tick) {
                kick |= make_ready_locked(i);
                woke_any = true;
            } else if (threads[i].state == KTHREAD_BLOCKED &&
                       threads[i].waiting_futex &&
                       threads[i].wake_tick != 0ULL &&
                       now >= threads[i].wake_tick) {
                threads[i].waiting_futex = false;
                threads[i].futex_timed_out = true;
                threads[i].wake_tick = 0ULL;
                kick |= make_ready_locked(i);
                woke_any = true;
            } else if (threads[i].state == KTHREAD_BLOCKED &&
                       threads[i].waiting_console &&
                       threads[i].wake_tick != 0ULL &&
                       now >= threads[i].wake_tick) {
                threads[i].waiting_console = false;
                threads[i].wake_tick = 0ULL;
                kick |= make_ready_locked(i);
                woke_any = true;
            } else if (threads[i].state == KTHREAD_BLOCKED &&
                       threads[i].waiting_i2c_hid &&
                       threads[i].wake_tick != 0ULL &&
                       now >= threads[i].wake_tick) {
                threads[i].waiting_i2c_hid = false;
                threads[i].wake_tick = 0ULL;
                kick |= make_ready_locked(i);
                woke_any = true;
            }
        }
    }

    struct kthread *cur = cur_thread();
    cur->ticks++;
    smp_account_tick(cur->is_idle);

    bool should_preempt = false;
    if (cur->is_idle) {
        should_preempt = woke_any || (cpu_rqs[me].count > 0U);
        if (!should_preempt) {
            uint32_t det = (uint32_t)smp_detected_count();
            if (det > SMP_MAX_CPUS) { det = SMP_MAX_CPUS; }
            for (uint32_t c = 0U; c < det; c++) {
                if (cpu_rqs[c].count > 0U) { should_preempt = true; break; }
            }
        }
    } else {
        if (cur->slice_remaining > 0U) { cur->slice_remaining--; }
        if (cur->slice_remaining == 0U) { should_preempt = true; }
    }

    if (should_preempt) {
        kick |= schedule_locked();
    }
    spinlock_irq_restore(&sched_lock, flags);
    sched_kick_cpus(kick);
}

size_t sched_snapshot(struct kthread_info *out, size_t max_entries)
{
    if (!sched_ready || out == NULL || max_entries == 0) { return 0; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    size_t count = 0;
    for (size_t i = 0; i < SCHED_MAX_THREADS && count < max_entries; i++) {
        if (threads[i].state == KTHREAD_UNUSED) { continue; }
        out[count].tid = threads[i].tid;
        out[count].pid = threads[i].pid;
        out[count].ppid = threads[i].ppid;
        out[count].pgid = threads[i].pgid;
        out[count].last_cpu = threads[i].last_cpu;
        out[count].state = threads[i].state;
        out[count].is_user = threads[i].is_user;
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

size_t sched_snapshot_vmas(uint32_t pid, struct vmm_vma_info *out, size_t max_entries)
{
    if (!sched_ready || out == NULL || max_entries == 0U) { return 0U; }
    struct vmm_address_space *space = NULL;
    uint64_t flags = spinlock_irq_save(&sched_lock);
    for (size_t i = 0U; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state != KTHREAD_UNUSED &&
            threads[i].state != KTHREAD_ZOMBIE &&
            threads[i].is_user &&
            threads[i].pid == pid &&
            threads[i].addr_space != NULL) {
            space = threads[i].addr_space;
            addr_space_ref(space);
            break;
        }
    }
    spinlock_irq_restore(&sched_lock, flags);

    if (space == NULL) { return 0U; }
    size_t count = vmm_vma_snapshot(space, out, max_entries);
    addr_space_unref(space);
    return count;
}
