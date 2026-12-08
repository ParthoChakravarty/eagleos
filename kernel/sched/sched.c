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

static spinlock_t sched_lock = SPINLOCK_INIT;
static struct kthread threads[SCHED_MAX_THREADS] __attribute__((aligned(16)));
static uint8_t default_fpu_state[512] __attribute__((aligned(16)));
static size_t current_slot = 0;
static size_t idle_slot = 1;
static uint32_t next_tid = 1;
static volatile uint32_t console_wake_seq = 0;
static volatile uint32_t i2c_hid_wake_seq = 0;
static bool sched_ready = false;

static void schedule_locked(void);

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
    write_fs_base_msr(cur->user_fs_base);
    fpu_restore_state(cur->fpu_state);
    enter_usermode(cur->user_entry_rip, cur->user_initial_rsp);
}

static void fork_child_entry(void *arg)
{
    (void)arg;
    struct kthread *cur = &threads[current_slot];
    gdt_set_kernel_stack(cur->kernel_stack_top);
    syscall_set_kernel_stack(cur->kernel_stack_top);
    vmm_switch_address_space(cur->addr_space);
    write_fs_base_msr(cur->user_fs_base);
    fpu_restore_state(cur->fpu_state);
    fork_child_return(&cur->fork_frame);
}

void kthread_bootstrap(kthread_fn_t entry, void *arg)
{
    spinlock_release(&sched_lock);
    __asm__ volatile ("sti" ::: "memory");
    if (entry != NULL) { entry(arg); }
    sched_exit_current(0);
}

static size_t pick_next_slot_locked(void)
{
    for (size_t offset = 1U; offset <= SCHED_MAX_THREADS; offset++) {
        size_t idx = (current_slot + offset) % SCHED_MAX_THREADS;
        if (idx == idle_slot) { continue; }
        if (threads[idx].state == KTHREAD_READY) { return idx; }
    }
    if (current_slot != idle_slot &&
        (threads[current_slot].state == KTHREAD_READY ||
         threads[current_slot].state == KTHREAD_RUNNING)) {
        return current_slot;
    }
    return idle_slot;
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

static void schedule_locked(void)
{
    size_t prev_idx = current_slot;
    struct kthread *prev = &threads[prev_idx];
    if (prev->state == KTHREAD_RUNNING) { prev->state = KTHREAD_READY; }

    size_t next_idx = pick_next_slot_locked();
    struct kthread *next = &threads[next_idx];
    next->state = KTHREAD_RUNNING;
    next->slice_remaining = SCHED_TIME_SLICE;

    if (next_idx == prev_idx) { return; }

    current_slot = next_idx;
    next->switches++;

    activate_thread_hw_state(prev, next);
    context_switch(&prev->rsp, next->rsp);
}

static int allocate_slot_locked(void)
{
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_UNUSED) { return (int)i; }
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
    if (!heap_is_initialized()) { return false; }

    spinlock_init(&sched_lock);
    memset(threads, 0, sizeof(threads));
    fpu_save_state(default_fpu_state);

    /* Next user PID starts at 1 so /bin/init becomes POSIX PID 1! */
    next_tid = 1;
    console_wake_seq = 0;

    /* Slot 0: kernel bootstrap context (PID 0). */
    struct kthread *boot = &threads[0];
    boot->tid = 0;
    boot->ppid = 0;
    boot->state = KTHREAD_RUNNING;
    boot->slice_remaining = SCHED_TIME_SLICE;
    strlcpy(boot->cwd, "/", sizeof(boot->cwd));
    strlcpy(boot->name, "kernel", sizeof(boot->name));
    current_slot = 0;

    /* Slot 1: dedicated idle loop (PID 0). */
    void *idle_stack = kmalloc(KTHREAD_STACK_SIZE);
    if (idle_stack == NULL) { return false; }

    struct kthread *idle = &threads[1];
    idle->tid = 0;
    idle->ppid = 0;
    idle->state = KTHREAD_READY;
    idle->slice_remaining = SCHED_TIME_SLICE;
    idle->is_idle = true;
    strlcpy(idle->cwd, "/", sizeof(idle->cwd));
    strlcpy(idle->name, "idle", sizeof(idle->name));
    setup_thread_stack(idle, idle_stack, idle_thread_main, NULL);
    idle_slot = 1;

    sched_ready = true;
    return true;
}

bool sched_is_initialized(void) { return sched_ready; }

void sched_reap_zombies(void)
{
    if (!sched_ready) { return; }
    for (;;) {
        void *stack_to_free = NULL;
        uint64_t flags = spinlock_irq_save(&sched_lock);
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (i == current_slot) { continue; }
            struct kthread *t = &threads[i];
            if (t->state == KTHREAD_ZOMBIE && !t->joinable) {
                stack_to_free = t->stack_base;
                memset(t, 0, sizeof(*t));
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
    memset(t, 0, sizeof(*t));
    t->tid = next_tid++;
    t->pid = t->tid;
    t->ppid = threads[current_slot].pid;
    t->pgid = t->pid;
    t->is_thread_leader = true;
    t->state = KTHREAD_READY;
    t->slice_remaining = SCHED_TIME_SLICE;
    t->joinable = joinable;
    strlcpy(t->cwd, "/", sizeof(t->cwd));
    strlcpy(t->name, (name != NULL && name[0] != '\0') ? name : "kthread", sizeof(t->name));
    setup_thread_stack(t, stack, entry, arg);

    int tid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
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
    memset(t, 0, sizeof(*t));
    space->brk_base = loaded.brk_start;
    space->brk_end = loaded.brk_start;
    space->mmap_next = USER_MMAP_BASE;
    t->tid = next_tid++;
    t->pid = t->tid;
    t->ppid = threads[current_slot].pid;
    t->pgid = t->pid;
    t->state = KTHREAD_READY;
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

    int pid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    return pid;
}

int process_fork(const struct syscall_frame *parent_frame)
{
    if (!sched_ready || parent_frame == NULL || !threads[current_slot].is_user) {
        return -EINVAL;
    }

    sched_reap_zombies();

    struct kthread *parent = &threads[current_slot];

    /* Save parent's live FPU/SSE registers so the child inherits them cleanly. */
    fpu_save_state(parent->fpu_state);

    struct vmm_address_space *child_space =
        (struct vmm_address_space *)kcalloc(1U, sizeof(struct vmm_address_space));
    if (child_space == NULL) { return -ENOMEM; }

    if (!vmm_clone_address_space_cow(child_space, parent->addr_space)) {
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
    memset(child, 0, sizeof(*child));
    child->tid = next_tid++;
    child->pid = child->tid;
    child->ppid = parent->pid;
    child->pgid = parent->pgid;
    child->state = KTHREAD_READY;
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

    int child_pid = (int)child->tid;
    spinlock_irq_restore(&sched_lock, flags);
    return child_pid;
}

int process_execve(const char *path, const char *const *argv, size_t argc,
                   const char *const *envp, size_t envc, void *free_before_jump)
{
    if (!sched_ready || path == NULL || path[0] == '\0' || !threads[current_slot].is_user) {
        return -EINVAL;
    }

    struct kthread *cur = &threads[current_slot];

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

    struct vmm_address_space *old_space = cur->addr_space;
    cur->addr_space = new_space;
    cur->user_entry_rip = loaded.entry_rip;
    cur->user_initial_rsp = loaded.user_rsp;
    cur->user_fs_base = 0ULL;
    cur->pending_signals = 0;
    memcpy(cur->fpu_state, default_fpu_state, sizeof(cur->fpu_state));
    strlcpy(cur->name, basename_of(normalized), sizeof(cur->name));

    vmm_switch_address_space(new_space);
    addr_space_unref(old_space);

    if (cur->fd_table != NULL) { vfs_close_cloexec(cur->fd_table); }
    gdt_set_kernel_stack(cur->kernel_stack_top);
    syscall_set_kernel_stack(cur->kernel_stack_top);
    write_fs_base_msr(0ULL);
    fpu_restore_state(cur->fpu_state);

    if (free_before_jump != NULL) { kfree(free_before_jump); }
    /* Never returns on success: jumps straight into the new Ring 3 image. */
    enter_usermode(loaded.entry_rip, loaded.user_rsp);
}

int process_waitpid(int pid, int *status_out, uint32_t wait_flags)
{
    if (!sched_ready || (pid == 0 || pid < -1)) { return -EINVAL; }

    uint32_t my_pid = threads[current_slot].pid;

    for (;;) {
        uint64_t flags = spinlock_irq_save(&sched_lock);

        int zombie_slot = -1;
        bool has_matching_child = false;

        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (i == current_slot || threads[i].state == KTHREAD_UNUSED || !threads[i].joinable) {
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
            if (threads[i].state == KTHREAD_ZOMBIE) {
                zombie_slot = (int)i;
                break;
            }
        }

        if (zombie_slot >= 0) {
            int reaped_pid = (int)threads[zombie_slot].pid;
            int exit_code = threads[zombie_slot].exit_code;
            void *stack_to_free = threads[zombie_slot].stack_base;
            memset(&threads[zombie_slot], 0, sizeof(struct kthread));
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

        threads[current_slot].waiting_child = true;
        threads[current_slot].wait_target_pid = pid;
        threads[current_slot].state = KTHREAD_BLOCKED;
        schedule_locked();
        spinlock_irq_restore(&sched_lock, flags);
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
    if (!sched_ready || !threads[current_slot].is_user ||
        entry_rip == 0 || entry_rip >= 0x0000800000000000ULL ||
        user_rsp == 0 || user_rsp >= 0x0000800000000000ULL ||
        fs_base >= 0x0000800000000000ULL) {
        return -EINVAL;
    }

    sched_reap_zombies();

    struct kthread *parent = &threads[current_slot];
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
    memset(t, 0, sizeof(*t));
    t->tid = next_tid++;
    t->pid = parent->pid;
    t->ppid = parent->ppid;
    t->pgid = parent->pgid;
    t->state = KTHREAD_READY;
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

    int child_tid = (int)t->tid;
    spinlock_irq_restore(&sched_lock, flags);
    return child_tid;
}

__attribute__((noreturn))
void sched_exit_thread(void)
{
    if (!sched_ready) { PANIC("sched_exit_thread called before sched_init"); }

    struct kthread *cur = &threads[current_slot];
    if (cur->is_idle) { PANIC("Idle thread attempted to exit"); }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    bool siblings_alive = false;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (i != current_slot &&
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

    struct kthread *cur = &threads[current_slot];
    if (cur->is_idle) { PANIC("Idle thread attempted to exit"); }

    uint32_t dying_pid = cur->pid;
    uint32_t parent_pid = cur->ppid;
    if (cur->is_user && dying_pid != 0U) {
        console_on_process_exit(dying_pid);
    }

    struct vmm_address_space *spaces_to_drop[SCHED_MAX_THREADS];
    struct vfs_fd_table *fds_to_drop[SCHED_MAX_THREADS];
    size_t drop_count = 0;

    uint64_t flags = spinlock_irq_save(&sched_lock);
    if (cur->is_user && dying_pid != 0U) {
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (i == current_slot || threads[i].state == KTHREAD_UNUSED ||
                !threads[i].is_user || threads[i].pid != dying_pid) {
                continue;
            }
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
    }
    spinlock_irq_restore(&sched_lock, flags);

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

    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_BLOCKED && threads[i].waiting_child) {
            int want = threads[i].wait_target_pid;
            if ((want == -1 && threads[i].pid == parent_pid) ||
                (want == (int)dying_pid)) {
                threads[i].waiting_child = false;
                threads[i].state = KTHREAD_READY;
            }
        }
    }

    schedule_locked();
    PANIC("Returned to exited zombie thread");
}

__attribute__((noreturn))
void kthread_exit(void) { sched_exit_current(0); }

int sched_futex_wait(uint64_t user_addr, int expected, uint64_t timeout_ms, bool has_timeout)
{
    if (!sched_ready || !threads[current_slot].is_user ||
        user_addr == 0 || (user_addr & 3ULL) != 0ULL) {
        return -EINVAL;
    }

    struct kthread *cur = &threads[current_slot];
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
    schedule_locked();

    bool timed_out = cur->futex_timed_out;
    cur->waiting_futex = false;
    cur->futex_timed_out = false;
    cur->futex_key = 0ULL;
    cur->wake_tick = 0ULL;
    spinlock_irq_restore(&sched_lock, flags);

    if (timed_out) { return -ETIMEDOUT; }
    if (sched_has_pending_fatal_signal()) { return -EINTR; }
    return 0;
}

int sched_futex_wake(uint64_t user_addr, int max_wake)
{
    if (!sched_ready || !threads[current_slot].is_user ||
        user_addr == 0 || (user_addr & 3ULL) != 0ULL) {
        return -EINVAL;
    }
    if (max_wake <= 0) { return 0; }

    struct kthread *cur = &threads[current_slot];
    uint64_t phys_key = 0;
    if (!vmm_translate(cur->addr_space, user_addr, &phys_key)) {
        return 0;
    }

    int woke = 0;
    uint64_t flags = spinlock_irq_save(&sched_lock);
    for (size_t i = 0; i < SCHED_MAX_THREADS && woke < max_wake; i++) {
        if (threads[i].state == KTHREAD_BLOCKED &&
            threads[i].waiting_futex &&
            threads[i].futex_key == phys_key) {
            threads[i].waiting_futex = false;
            threads[i].futex_timed_out = false;
            threads[i].wake_tick = 0ULL;
            threads[i].state = KTHREAD_READY;
            woke++;
        }
    }
    spinlock_irq_restore(&sched_lock, flags);
    return woke;
}

int64_t process_brk(uint64_t new_brk)
{
    if (!sched_ready || !threads[current_slot].is_user || threads[current_slot].addr_space == NULL) {
        return -EINVAL;
    }
    struct kthread *cur = &threads[current_slot];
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

int64_t process_mmap(uint64_t addr, size_t len, uint32_t prot, uint32_t flags, int fd, int64_t offset)
{
    if (!sched_ready || !threads[current_slot].is_user || len == 0) { return -EINVAL; }

    struct kthread *cur = &threads[current_slot];
    uint64_t aligned_len = ((uint64_t)len + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
    if (aligned_len == 0 || aligned_len > (64ULL * 1024ULL * 1024ULL)) {
        return -ENOMEM;
    }

    bool is_anon = (flags & EAGLEOS_MAP_ANONYMOUS) != 0U;
    bool is_fb = false;
    bool is_shm_shared = false;
    struct vfs_node *shm_node = NULL;
    uint64_t fb_phys_base = 0ULL;

    if (!is_anon) {
        if (fd < 0 || offset < 0 || ((uint64_t)offset & (VMM_PAGE_SIZE - 1ULL)) != 0) {
            return -EINVAL;
        }
        struct vfs_file *f = vfs_fd_get_file(cur->fd_table, fd);
        if (f == NULL) { return -EBADF; }
        bool fb_node = (f->node != NULL) && devfs_is_fb_node(f->node);
        bool shm_f = (f->node != NULL) && shmfs_is_file_node(f->node) &&
                     ((flags & EAGLEOS_MAP_SHARED) != 0U);
        enum vfs_node_type ntype = (f->node != NULL) ? f->node->type : VFS_TYPE_FILE;
        if (shm_f) {
            vfs_node_ref(f->node);
            shm_node = f->node;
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
            uint64_t shm_aligned = (shm_node->size + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
            if (shm_aligned == 0ULL || (uint64_t)offset > shm_aligned ||
                aligned_len > shm_aligned - (uint64_t)offset) {
                vfs_node_unref(shm_node);
                return -EINVAL;
            }
            is_shm_shared = true;
        } else if (ntype != VFS_TYPE_FILE) {
            return -ENODEV;
        }
    }

    uint64_t base;
    if ((flags & EAGLEOS_MAP_FIXED) != 0U) {
        if (addr == 0 || (addr & (VMM_PAGE_SIZE - 1ULL)) != 0 ||
            addr >= 0x00007F0000000000ULL || aligned_len > 0x00007F0000000000ULL - addr) {
            if (shm_node != NULL) { vfs_node_unref(shm_node); }
            return -EINVAL;
        }
        base = addr;
        for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
            uint64_t old_phys = 0;
            if (vmm_unmap_page_in(cur->addr_space, base + off, &old_phys) && old_phys != 0ULL) {
                void *pv = pmm_phys_to_virt(old_phys);
                if (pv != NULL) { (void)pmm_free_page(pv); }
            }
        }
    } else {
        /* Always allocate non-FIXED mappings sequentially from mmap_next so hints never clobber live DSOs. */
        base = cur->addr_space->mmap_next;
    }

    if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > USER_MMAP_LIMIT) {
        if (shm_node != NULL) { vfs_node_unref(shm_node); }
        return -ENOMEM;
    }

    uint64_t vmm_flags = VMM_FLAG_USER;
    if ((prot & EAGLEOS_PROT_WRITE) != 0U) { vmm_flags |= VMM_FLAG_WRITABLE; }
    if ((prot & EAGLEOS_PROT_EXEC) == 0U)  { vmm_flags |= VMM_FLAG_NO_EXECUTE; }
    if ((flags & EAGLEOS_MAP_SHARED) != 0U) { vmm_flags |= VMM_FLAG_SHARED; }

    if (is_fb) {
        uint64_t fb_flags = vmm_flags | VMM_FLAG_SHARED | VMM_FLAG_DEVICE | VMM_FLAG_WRITE_THROUGH;
        for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
            uint64_t phys = fb_phys_base + (uint64_t)offset + off;
            if (!vmm_map_page_in(cur->addr_space, base + off, phys, fb_flags)) {
                for (uint64_t u = 0; u < off; u += VMM_PAGE_SIZE) {
                    (void)vmm_unmap_page_in(cur->addr_space, base + u, NULL);
                }
                return -ENOMEM;
            }
        }
        if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > cur->addr_space->mmap_next) {
            cur->addr_space->mmap_next = base + aligned_len;
        }
        return (int64_t)base;
    }

    if (is_shm_shared) {
        uint64_t shm_flags = vmm_flags | VMM_FLAG_SHARED;
        size_t base_pg = (size_t)((uint64_t)offset / VMM_PAGE_SIZE);
        for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
            uint64_t phys = 0ULL;
            size_t pg_idx = base_pg + (size_t)(off / VMM_PAGE_SIZE);
            if (!shmfs_get_page_phys(shm_node, pg_idx, &phys) ||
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
                vfs_node_unref(shm_node);
                return -ENOMEM;
            }
        }
        vfs_node_unref(shm_node);
        if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > cur->addr_space->mmap_next) {
            cur->addr_space->mmap_next = base + aligned_len;
        }
        return (int64_t)base;
    }

    for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
        void *page = pmm_alloc_page();
        if (page == NULL) {
            for (uint64_t u = 0; u < off; u += VMM_PAGE_SIZE) {
                uint64_t phys = 0;
                if (vmm_unmap_page_in(cur->addr_space, base + u, &phys) && phys != 0ULL) {
                    (void)pmm_free_page(pmm_phys_to_virt(phys));
                }
            }
            return -ENOMEM;
        }

        if (!is_anon && off < (uint64_t)len) {
            size_t want = (size_t)VMM_PAGE_SIZE;
            if (off + want > (uint64_t)len) { want = (size_t)((uint64_t)len - off); }
            (void)vfs_pread(cur->fd_table, fd, page, want, (uint64_t)offset + off);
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
            return -ENOMEM;
        }
    }

    if ((flags & EAGLEOS_MAP_FIXED) == 0U && base + aligned_len > cur->addr_space->mmap_next) {
        cur->addr_space->mmap_next = base + aligned_len;
    }
    return (int64_t)base;
}

int process_mprotect(uint64_t addr, size_t len, uint32_t prot)
{
    if (!sched_ready || !threads[current_slot].is_user || len == 0 ||
        (addr & (VMM_PAGE_SIZE - 1ULL)) != 0) {
        return -EINVAL;
    }
    bool writable = (prot & EAGLEOS_PROT_WRITE) != 0U;
    bool executable = (prot & EAGLEOS_PROT_EXEC) != 0U;
    return vmm_protect_range(threads[current_slot].addr_space, addr, len, writable, executable)
               ? 0 : -ENOMEM;
}

int sched_set_fs_base(uint64_t fs_base)
{
    if (!sched_ready || !threads[current_slot].is_user) { return -EINVAL; }
    if (fs_base >= 0x0000800000000000ULL) { return -EINVAL; }
    threads[current_slot].user_fs_base = fs_base;
    write_fs_base_msr(fs_base);
    return 0;
}

uint64_t sched_get_fs_base(void)
{
    if (!sched_ready || !threads[current_slot].is_user) { return 0ULL; }
    return threads[current_slot].user_fs_base;
}

int process_munmap(uint64_t addr, size_t len)
{
    if (!sched_ready || !threads[current_slot].is_user ||
        len == 0 || (addr & (VMM_PAGE_SIZE - 1ULL)) != 0 ||
        addr < USER_MMAP_BASE || addr >= USER_MMAP_LIMIT) {
        return -EINVAL;
    }

    struct kthread *cur = &threads[current_slot];
    uint64_t aligned_len = ((uint64_t)len + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
    if (aligned_len > USER_MMAP_LIMIT - addr) { return -EINVAL; }

    for (uint64_t off = 0; off < aligned_len; off += VMM_PAGE_SIZE) {
        uint64_t phys = 0;
        if (vmm_unmap_page_in(cur->addr_space, addr + off, &phys) && phys != 0ULL) {
            void *pv = pmm_phys_to_virt(phys);
            if (pv != NULL) { (void)pmm_free_page(pv); }
        }
    }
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

static void deliver_signal_locked(struct kthread *t, int sig)
{
    uint64_t bit = sig_bit(sig);
    if (sig != SIGKILL && (t->ignored_signals & bit) != 0ULL) {
        return;
    }
    t->pending_signals |= bit;
    /* Wake target only if the signal is currently deliverable (unblocked or SIGKILL). */
    if ((sig == SIGKILL || (t->blocked_signals & bit) == 0ULL) &&
        (t->state == KTHREAD_SLEEPING || t->state == KTHREAD_BLOCKED)) {
        t->waiting_console = false;
        t->waiting_child = false;
        t->waiting_futex = false;
        t->state = KTHREAD_READY;
    }
}

int sched_send_signal(int pid, int sig)
{
    if (!sched_ready || sig < 0 || sig > 64) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    struct kthread *cur = &threads[current_slot];
    bool matched = false;

    if (pid > 0) {
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (threads[i].state != KTHREAD_UNUSED &&
                threads[i].state != KTHREAD_ZOMBIE &&
                threads[i].is_user &&
                ((int)threads[i].pid == pid || (int)threads[i].tid == pid)) {
                matched = true;
                if (sig > 0) { deliver_signal_locked(&threads[i], sig); }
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
                if (sig > 0) { deliver_signal_locked(&threads[i], sig); }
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
                if (sig > 0) { deliver_signal_locked(&threads[i], sig); }
            }
        }
    } else {
        /* pid == -1: all user processes except PID 1 and caller. */
        for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
            if (threads[i].state != KTHREAD_UNUSED &&
                threads[i].state != KTHREAD_ZOMBIE &&
                threads[i].is_user &&
                threads[i].tid > 1U &&
                i != current_slot) {
                matched = true;
                if (sig > 0) { deliver_signal_locked(&threads[i], sig); }
            }
        }
    }

    spinlock_irq_restore(&sched_lock, flags);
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
        threads[current_slot].ignored_signals |= bit;
        threads[current_slot].pending_signals &= ~bit;
    } else {
        threads[current_slot].ignored_signals &= ~bit;
    }
    spinlock_irq_restore(&sched_lock, flags);
    return 0;
}

int sched_sigprocmask(int how, const uint64_t *new_mask, uint64_t *old_mask)
{
    if (!sched_ready || !threads[current_slot].is_user) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    struct kthread *cur = &threads[current_slot];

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
    if (!sched_ready || !threads[current_slot].is_user || pid < 0 || pgid < 0) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    struct kthread *cur = &threads[current_slot];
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
    if (!sched_ready || !threads[current_slot].is_user || pid < 0) {
        return -EINVAL;
    }

    uint64_t flags = spinlock_irq_save(&sched_lock);
    uint32_t target_pid = (pid == 0) ? threads[current_slot].tid : (uint32_t)pid;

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
    if (!sched_ready || !threads[current_slot].is_user) { return false; }
    struct kthread *cur = &threads[current_slot];
    return fatal_signal_mask(cur->pending_signals, cur->ignored_signals, cur->blocked_signals) != 0ULL;
}

void sched_check_pending_signals(void)
{
    if (!sched_ready || !threads[current_slot].is_user) { return; }
    struct kthread *cur = &threads[current_slot];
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

uint32_t sched_current_pid(void) { return sched_ready ? threads[current_slot].pid : 0; }
uint32_t sched_current_tid(void) { return sched_ready ? threads[current_slot].tid : 0; }
uint32_t sched_current_ppid(void) { return sched_ready ? threads[current_slot].ppid : 0; }
const char *sched_current_name(void) { return sched_ready ? threads[current_slot].name : "kernel"; }
bool sched_current_is_user(void) { return sched_ready && threads[current_slot].is_user; }

struct vmm_address_space *sched_current_address_space(void)
{
    if (!sched_ready) { return vmm_kernel_space(); }
    return (threads[current_slot].addr_space != NULL)
               ? threads[current_slot].addr_space : vmm_kernel_space();
}

struct vfs_fd_table *sched_current_fd_table(void)
{
    if (!sched_ready) { return vfs_kernel_fd_table(); }
    return (threads[current_slot].fd_table != NULL)
               ? threads[current_slot].fd_table : vfs_kernel_fd_table();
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
        if (i == idle_slot || i == current_slot) { continue; }
        if (threads[i].state == KTHREAD_READY) { found = true; break; }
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
        threads[current_slot].wake_tick = target_tick;
        threads[current_slot].state = KTHREAD_SLEEPING;
        schedule_locked();
        spinlock_irq_restore(&sched_lock, flags);
    }
}

void sched_wait_console_timeout(uint64_t deadline_tick, bool has_deadline)
{
    if (!sched_ready) { __asm__ volatile ("sti\n\thlt" ::: "memory"); return; }

    uint32_t seq_before = __atomic_load_n(&console_wake_seq, __ATOMIC_ACQUIRE);
    uint64_t flags = spinlock_irq_save(&sched_lock);
    if (__atomic_load_n(&console_wake_seq, __ATOMIC_ACQUIRE) == seq_before &&
        !sched_has_pending_fatal_signal() &&
        (!has_deadline || timer_get_ticks() < deadline_tick)) {
        threads[current_slot].waiting_console = true;
        threads[current_slot].wake_tick = has_deadline ? deadline_tick : 0ULL;
        threads[current_slot].state = KTHREAD_BLOCKED;
        schedule_locked();
        threads[current_slot].waiting_console = false;
        threads[current_slot].wake_tick = 0ULL;
    }
    spinlock_irq_restore(&sched_lock, flags);
}

void sched_wait_console(void)
{
    sched_wait_console_timeout(0ULL, false);
}

void sched_wait_i2c_hid(void)
{
    if (!sched_ready) { __asm__ volatile ("sti\n\thlt" ::: "memory"); return; }
    uint32_t seq_before = __atomic_load_n(&i2c_hid_wake_seq, __ATOMIC_ACQUIRE);
    uint64_t flags = spinlock_irq_save(&sched_lock);
    if (__atomic_load_n(&i2c_hid_wake_seq, __ATOMIC_ACQUIRE) == seq_before &&
        !sched_has_pending_fatal_signal()) {
        threads[current_slot].waiting_i2c_hid = true;
        threads[current_slot].state = KTHREAD_BLOCKED;
        schedule_locked();
        threads[current_slot].waiting_i2c_hid = false;
    }
    spinlock_irq_restore(&sched_lock, flags);
}

void sched_wake_i2c_hid(void)
{
    if (!sched_ready) { return; }
    uint64_t flags = spinlock_irq_save(&sched_lock);
    __atomic_add_fetch(&i2c_hid_wake_seq, 1U, __ATOMIC_RELEASE);
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == KTHREAD_BLOCKED && threads[i].waiting_i2c_hid) {
            threads[i].waiting_i2c_hid = false;
            threads[i].state = KTHREAD_READY;
        }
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
            threads[i].wake_tick = 0ULL;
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
        } else if (threads[i].state == KTHREAD_BLOCKED &&
                   threads[i].waiting_futex &&
                   threads[i].wake_tick != 0ULL &&
                   now >= threads[i].wake_tick) {
            threads[i].waiting_futex = false;
            threads[i].futex_timed_out = true;
            threads[i].wake_tick = 0ULL;
            threads[i].state = KTHREAD_READY;
            woke_any = true;
        } else if (threads[i].state == KTHREAD_BLOCKED &&
                   threads[i].waiting_console &&
                   threads[i].wake_tick != 0ULL &&
                   now >= threads[i].wake_tick) {
            threads[i].waiting_console = false;
            threads[i].wake_tick = 0ULL;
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

    if (should_preempt) { schedule_locked(); }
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
        out[count].pid = threads[i].pid;
        out[count].ppid = threads[i].ppid;
        out[count].pgid = threads[i].pgid;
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
