#ifndef EAGLEOS_SCHED_H
#define EAGLEOS_SCHED_H

#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCHED_MAX_THREADS  32U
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
    enum kthread_state state;
    bool is_user;
    uint64_t ticks;
    uint64_t switches;
    char name[SCHED_NAME_MAX];
};

bool sched_init(void);
bool sched_is_initialized(void);

int kthread_create(const char *name, kthread_fn_t entry, void *arg, bool joinable);
int kthread_join(int tid);
__attribute__((noreturn)) void kthread_exit(void);

int process_spawn(const char *cwd, const char *path, const char *const *argv, size_t argc);
int process_waitpid(int pid, int *status_out);
__attribute__((noreturn)) void sched_exit_current(int exit_code);

uint32_t sched_current_tid(void);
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
void sched_wake_console(void);
void sched_on_tick(void);
void sched_reap_zombies(void);

size_t sched_snapshot(struct kthread_info *out, size_t max_entries);
const char *kthread_state_name(enum kthread_state state);

#endif
