#ifndef EAGLEOS_SCHED_H
#define EAGLEOS_SCHED_H

#include <eagleos/syscall.h>
#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCHED_MAX_THREADS  96U
#define SCHED_NAME_MAX     32U
#define SCHED_TIME_SLICE   5U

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
    uint32_t pid;
    uint32_t ppid;
    uint32_t pgid;
    uint32_t last_cpu;
    enum kthread_state state;
    bool is_user;
    uint64_t ticks;
    uint64_t switches;
    char name[SCHED_NAME_MAX];
};

bool sched_init(void);
bool sched_is_initialized(void);

/* Phase 19.2 Parallel SMP scheduler bring-up */
void sched_ap_register(uint32_t cpu_index);
__attribute__((noreturn)) void sched_ap_enter(void);
void sched_enable_smp(void);
bool sched_is_smp_enabled(void);
void sched_on_resched_ipi(void);

int kthread_create(const char *name, kthread_fn_t entry, void *arg, bool joinable);
int kthread_join(int tid);
__attribute__((noreturn)) void kthread_exit(void);

/* Unix process lifecycle */
int process_spawn(const char *cwd, const char *path, const char *const *argv, size_t argc,
                  const char *const *envp, size_t envc);
int process_fork(const struct syscall_frame *parent_frame);
int process_execve(const char *path, const char *const *argv, size_t argc,
                   const char *const *envp, size_t envc, void *free_before_jump);
int process_waitpid(int pid, int *status_out, uint32_t flags);
int process_clone_thread(uint64_t entry_rip, uint64_t user_rsp, uint64_t fs_base);
__attribute__((noreturn)) void sched_exit_current(int exit_code);
__attribute__((noreturn)) void sched_exit_thread(void);
int sched_futex_wait(uint64_t user_addr, int expected, uint64_t timeout_ms, bool has_timeout);
int sched_futex_wake(uint64_t user_addr, int max_wake);

/* User memory management (brk / mmap / munmap) */
int64_t process_brk(uint64_t new_brk);
int64_t process_mmap(uint64_t addr, size_t len, uint32_t prot, uint32_t flags, int fd, int64_t offset);
int process_munmap(uint64_t addr, size_t len);
int process_mprotect(uint64_t addr, size_t len, uint32_t prot);

/* Thread-Local Storage (IA32_FS_BASE for mlibc / errno / TLS) */
int sched_set_fs_base(uint64_t fs_base);
uint64_t sched_get_fs_base(void);

/* POSIX signals */
int sched_send_signal(int pid, int sig);
int sched_set_sigaction(int sig, uint64_t handler);
int sched_sigprocmask(int how, const uint64_t *new_mask, uint64_t *old_mask);
int sched_setpgid(int pid, int pgid);
int sched_getpgid(int pid);
bool sched_has_pending_fatal_signal(void);
void sched_check_pending_signals(void);

uint32_t sched_current_pid(void);
uint32_t sched_current_tid(void);
uint32_t sched_current_ppid(void);
const char *sched_current_name(void);
bool sched_current_is_user(void);
struct vmm_address_space *sched_current_address_space(void);
struct vfs_fd_table *sched_current_fd_table(void);
const char *sched_current_cwd(void);
int sched_set_current_cwd(const char *path);

bool sched_has_ready_work(void);
void sched_yield(void);
void sched_sleep_ms(uint64_t milliseconds);
void sched_wait_console(void);
void sched_wait_console_timeout(uint64_t deadline_tick, bool has_deadline);
void sched_wake_console(void);
void sched_wait_i2c_hid(const volatile uint32_t *pending_flag);
void sched_wait_i2c_hid_timeout(const volatile uint32_t *pending_flag, uint64_t deadline_tick, bool has_deadline);
void sched_wake_i2c_hid(void);
void sched_on_tick(void);
void sched_reap_zombies(void);

size_t sched_snapshot(struct kthread_info *out, size_t max_entries);
size_t sched_snapshot_vmas(uint32_t pid, struct vmm_vma_info *out, size_t max_entries);
const char *kthread_state_name(enum kthread_state state);

#endif
