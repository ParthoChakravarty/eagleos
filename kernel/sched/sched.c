#include <eagleos/sched.h>
#include <eagleos/console.h>
#include <eagleos/elf.h>
#include <eagleos/errno.h>
#include <eagleos/gdt.h>
#include <eagleos/heap.h>
#include <eagleos/panic.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define KTHREAD_STACK_SIZE 16384U

struct kthread {
    uint32_t tid;
    enum kthread_state state;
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
    bool waiting_console;
    int exit_code;
    int joiner_slot;
    uint64_t user_entry_rip;
    uint64_t user_initial_rsp;
    struct vmm_address_space *addr_space;
    struct vfs_fd_table *fd_table;
    char cwd[VFS_PATH_MAX];
    char name[SCHED_NAME_MAX];
};

extern void context_switch(uint64_t **old_rsp_ptr, uint64_t *new_rsp);
extern void kthread_trampoline(void);
extern void enter_usermode(uint64_t user_rip, uint64_t user_rsp) __attribute__((noreturn));

static spinlock_t sched_lock = SPINLOCK_INIT;
static struct kthread threads[SCHED_MAX_THREADS];
static size_t current_slot = 0;
static size_t idle_slot = 1;
static uint32_t next_tid = 1;
static volatile uint32_t console_wake_seq = 0;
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

static void user_process_entry(void *arg)
{
    (void)arg;
    struct kthread *cur = &threads[current_slot];
    gdt_set_kernel_stack(cur->kernel_stack_top);
    syscall_set_kernel_stack(cur->kernel_stack_top);
    vmm_switch_address_space(cur->addr_space);
    enter_usermode(cur->user_entry_rip, cur->user_initial_rsp);
}

void kthread_bootstrap(kthread_fn_t entry, void *arg)
{
    spinlock_release(&sched_lock);
    __asm__ volatile ("sti" ::: "memory");
    if (entry != NULL) {
        entry(arg);
    }
    sched_exit_current(0);
}

static size_t pick_next_slot_locked(void)
{
    for (size_t offset = 1U; offset <= SCHED_MAX_THREADS; offset++) {
        size_t idx = (current_slot + offset) % SCHED_MAX_THREADS;
        if (idx != idle_slot && threads[idx].state == KTHREAD_READY) {
            return idx;
        }
    }
    if (current_slot != idle_slot &&
        (threads[current_slot].state == KTHREAD_READY ||
         threads[current_slot].state == KTHREAD_RUNNING)) {
        return current_slot;
    }
    return idle_slot;
}

static void activate_thread_hw_state(const struct kthread *next)
{
    if (next->kernel_stack_top != 0) {
        gdt_set_kernel_stack(next->kernel_stack_top);
        syscall_set_kernel_stack(next->kernel_stack_top);
    }
    const struct vmm_address_space *target_space =
        (next->addr_space != NULL) ? next->addr_space : vmm_kernel_space();
    if (target_space != NULL) {
        vmm_switch_address_space(target_space);
    }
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
    activate_thread_hw_state(next);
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
    if (!heap_is_initialized()) {
        return false;
    }
    spinlock_init(&sched_lock);
    memset(threads, 0, sizeof(threads));
    next_tid = 1;
    console_wake_seq = 0;

    struct kthread *boot = &threads[0];
    boot->tid = next_tid++;
    boot->state = KTHREAD_RUNNING;
    boot->slice_remaining = SCHED_TIME_SLICE;
    boot->joiner_slot = -1;
    strlcpy(boot->cwd, "/", sizeof(boot->cwd));
    strlcpy(boot->name, "kernel", sizeof(boot->name));
    current_slot = 0;

    void *idle_stack = kmalloc(KTHREAD_STACK_SIZE);
    if (idle_stack == NULL) {
        return false;
    }
    struct kthread *idle = &threads[1];
    idle->tid = 0;
    idle->state = KTHREAD_READY;
    idle->slice_remaining = SCHED_TIME_SLICE;
    idle->is_idle = true;
    idle->joiner_slot = -1;
    strlcpy(idle->cwd, "/", sizeof(idle->cwd));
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
            if (i != current_slot && threads[i].state == KTHREAD_ZOMBIE && !threads[i].joinable) {
                stack_to_free = threads[i].stack_base;
                memset(&threads[i], 0, sizeof(struct kthread));
                threads[i].state = KTHREAD_UNUSED;
                threads[i].joiner_slot = -1;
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
    t->joiner_slot = -1;
    strlcpy(t->cwd, "/", sizeof(t->cwd));
    strlcpy(t->name, (name != NULL && name[0] != '\0') ? name : "kthread", sizeof(t->name));
    setup_thread_stack(t, stack, entry, arg);
    int tid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    return tid;
}

static const char *basename_of(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return "user";
    }
    const char *last = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' && p[1] != '\0') {
            last = p + 1;
        }
    }
    return last;
}

int process_spawn(const char *cwd, const char *path, const char *const *argv, size_t argc)
{
    if (!sched_ready || path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    sched_reap_zombies();

    const char *effective_cwd = (cwd != NULL && cwd[0] == '/') ? cwd : "/";
    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(effective_cwd, path, normalized, sizeof(normalized));
    if (rc < 0) {
        return rc;
    }

    struct vmm_address_space *space =
        (struct vmm_address_space *)kcalloc(1U, sizeof(struct vmm_address_space));
    if (space == NULL) {
        return -ENOMEM;
    }
    if (!vmm_create_address_space(space)) {
        kfree(space);
        return -ENOMEM;
    }

    const char *fallback_argv[1] = { normalized };
    const char *const *use_argv = (argv != NULL && argc > 0) ? argv : fallback_argv;
    size_t use_argc = (argv != NULL && argc > 0) ? argc : 1U;

    struct elf_load_result loaded;
    rc = elf_load_from_vfs(effective_cwd, normalized, use_argv, use_argc, space, &loaded);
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
    memset(t, 0, sizeof(*t));
    t->tid = next_tid++;
    t->state = KTHREAD_READY;
    t->slice_remaining = SCHED_TIME_SLICE;
    t->joinable = true;
    t->is_user = true;
    t->joiner_slot = -1;
    t->user_entry_rip = loaded.entry_rip;
    t->user_initial_rsp = loaded.user_rsp;
    t->addr_space = space;
    t->fd_table = fds;
    strlcpy(t->cwd, effective_cwd, sizeof(t->cwd));
    strlcpy(t->name, basename_of(normalized), sizeof(t->name));
    setup_thread_stack(t, kstack, user_process_entry, NULL);

    int pid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    return pid;
}

int process_waitpid(int pid, int *status_out)
{
    if (!sched_ready || pid <= 0) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    int target_slot = -1;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state != KTHREAD_UNUSED && (int)threads[i].tid == pid) {
            target_slot = (int)i;
            break;
        }
    }
    if (target_slot < 0) {
        spinlock_irq_restore(&sched_lock, flags);
        return -ECHILD;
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

    int exit_code = threads[target_slot].exit_code;
    void *stack_to_free = threads[target_slot].stack_base;
    memset(&threads[target_slot], 0, sizeof(struct kthread));
    threads[target_slot].state = KTHREAD_UNUSED;
    threads[target_slot].joiner_slot = -1;
    spinlock_irq_restore(&sched_lock, flags);

    if (stack_to_free != NULL) {
        kfree(stack_to_free);
    }
    if (status_out != NULL) {
        *status_out = exit_code;
    }
    return pid;
}

int kthread_join(int tid)
{
    int rc = process_waitpid(tid, NULL);
    if (rc == -ECHILD) {
        return -ESRCH;
    }
    return (rc > 0) ? 0 : rc;
}

__attribute__((noreturn))
void sched_exit_current(int exit_code)
{
    if (!sched_ready) {
        PANIC("sched_exit_current called before sched_init");
    }
    struct kthread *cur = &threads[current_slot];
    if (cur->is_idle) {
        PANIC("Idle thread attempted to exit");
    }

    struct vmm_address_space *space = cur->addr_space;
    struct vfs_fd_table *fds = cur->fd_table;
    cur->addr_space = NULL;
    cur->fd_table = NULL;

    if (space != NULL) {
        vmm_switch_address_space(vmm_kernel_space());
        (void)vmm_destroy_address_space(space, true);
        kfree(space);
    }
    if (fds != NULL) {
        vfs_fd_table_destroy(fds);
        kfree(fds);
    }

    (void)spinlock_irq_save(&sched_lock);
    cur->exit_code = exit_code;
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

__attribute__((noreturn))
void kthread_exit(void)
{
    sched_exit_current(0);
}

uint32_t sched_current_tid(void) { return sched_ready ? threads[current_slot].tid : 0; }
const char *sched_current_name(void) { return sched_ready ? threads[current_slot].name : "kernel"; }
bool sched_current_is_user(void) { return sched_ready && threads[current_slot].is_user; }

struct vmm_address_space *sched_current_address_space(void)
{
    if (!sched_ready) { return vmm_kernel_space(); }
    return (threads[current_slot].addr_space != NULL) ? threads[current_slot].addr_space : vmm_kernel_space();
}

struct vfs_fd_table *sched_current_fd_table(void)
{
    if (!sched_ready) { return vfs_kernel_fd_table(); }
    return (threads[current_slot].fd_table != NULL) ? threads[current_slot].fd_table : vfs_kernel_fd_table();
}

const char *sched_current_cwd(void)
{
    if (!sched_ready || threads[current_slot].cwd[0] == '\0') { return "/"; }
    return threads[current_slot].cwd;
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
    strlcpy(threads[current_slot].cwd, normalized, sizeof(threads[current_slot].cwd));
    return 0;
}

bool sched_has_ready_work(void)
{
    if (!sched_ready) { return false; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    bool found = false;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (i != idle_slot && i != current_slot && threads[i].state == KTHREAD_READY) {
            found = true;
            break;
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
    return found;
}

void sched_yield(void)
{
    if (!sched_ready) { return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    schedule_locked();
    spinlock_irq_restore(&sched_lock, flags);
}

void sched_sleep_ms(uint64_t milliseconds)
{
    if (!sched_ready) { return; }
    if (milliseconds == 0) { sched_yield(); return; }
    uint64_t wait_ticks = (milliseconds * TIMER_HZ + 999ULL) / 1000ULL;
    if (wait_ticks == 0) { wait_ticks = 1; }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    struct kthread *cur = &threads[current_slot];
    cur->wake_tick = timer_get_ticks() + wait_ticks;
    cur->state = KTHREAD_SLEEPING;
    schedule_locked();
    spinlock_irq_restore(&sched_lock, flags);
}

void sched_wait_console(void)
{
    if (!sched_ready) {
        __asm__ volatile ("sti\n\thlt" ::: "memory");
        return;
    }
    uint32_t seq_before = __atomic_load_n(&console_wake_seq, __ATOMIC_ACQUIRE);
    uint64_t flags = spinlock_irq_save(&sched_lock);
    if (__atomic_load_n(&console_wake_seq, __ATOMIC_ACQUIRE) == seq_before) {
        threads[current_slot].waiting_console = true;
        threads[current_slot].state = KTHREAD_BLOCKED;
        schedule_locked();
    }
    spinlock_irq_restore(&sched_lock, flags);
}

void sched_wake_console(void)
{
    if (!sched_ready) { return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    __atomic_add_fetch(&console_wake_seq, 1U, __ATOMIC_RELEASE);
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_BLOCKED && threads[i].waiting_console) {
            threads[i].waiting_console = false;
            threads[i].state = KTHREAD_READY;
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
}

void sched_on_tick(void)
{
    if (!sched_ready) { return; }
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
        if (cur->slice_remaining > 0) { cur->slice_remaining--; }
        if (cur->slice_remaining == 0) { should_preempt = true; }
    }
    if (should_preempt) {
        schedule_locked();
    }
    spinlock_irq_restore(&sched_lock, flags);
}

size_t sched_snapshot(struct kthread_info *out, size_t max_entries)
{
    if (!sched_ready || out == NULL || max_entries == 0) { return 0; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    size_t count = 0;
    for (size_t i = 0; i < SCHED_MAX_THREADS && count < max_entries; i++) {
        if (threads[i].state == KTHREAD_UNUSED) { continue; }
        out[count].tid = threads[i].tid;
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
