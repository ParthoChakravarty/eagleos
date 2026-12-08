#include <eagleos_user.h>

const char *__eagleos_execfn = "";
extern int main(int argc, char **argv, char **envp);

static inline int64_t syscall0(uint64_t num)
{
    int64_t ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(num) : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t syscall1(uint64_t num, uint64_t a1)
{
    int64_t ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(num), "D"(a1) : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t syscall2(uint64_t num, uint64_t a1, uint64_t a2)
{
    int64_t ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t syscall3(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3)
{
    int64_t ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

__attribute__((noreturn))
void __eagleos_start(int argc, char **argv, char **envp, const uint64_t *auxv)
{
    if (auxv != NULL) {
        for (size_t i = 0; auxv[i] != 0ULL; i += 2U) {
            if (auxv[i] == 31ULL && auxv[i + 1U] != 0ULL) {
                __eagleos_execfn = (const char *)(uintptr_t)auxv[i + 1U];
                break;
            }
        }
    }
    int rc = main(argc, argv, envp);
    sys_exit(rc);
}

__attribute__((noreturn))
void sys_exit(int status)
{
    (void)syscall1(SYS_EXIT, (uint64_t)(int64_t)status);
    for (;;) { __asm__ volatile ("pause"); }
}

int64_t sys_read(int fd, void *buf, size_t count) { return syscall3(SYS_READ, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf, (uint64_t)count); }
int64_t sys_write(int fd, const void *buf, size_t count) { return syscall3(SYS_WRITE, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf, (uint64_t)count); }
int sys_open(const char *path, uint32_t flags, uint32_t mode) { return (int)syscall3(SYS_OPEN, (uint64_t)(uintptr_t)path, (uint64_t)flags, (uint64_t)mode); }
int sys_close(int fd) { return (int)syscall1(SYS_CLOSE, (uint64_t)(int64_t)fd); }
int64_t sys_lseek(int fd, int64_t offset, int whence) { return syscall3(SYS_LSEEK, (uint64_t)(int64_t)fd, (uint64_t)offset, (uint64_t)(int64_t)whence); }
int sys_stat(const char *path, struct eagleos_stat *out) { return (int)syscall2(SYS_STAT, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)out); }
int sys_readdir(const char *path, size_t index, struct eagleos_dirent *out) { return (int)syscall3(SYS_READDIR, (uint64_t)(uintptr_t)path, (uint64_t)index, (uint64_t)(uintptr_t)out); }
int sys_mkdir(const char *path, uint32_t mode) { return (int)syscall2(SYS_MKDIR, (uint64_t)(uintptr_t)path, (uint64_t)mode); }
int sys_unlink(const char *path) { return (int)syscall1(SYS_UNLINK, (uint64_t)(uintptr_t)path); }
int sys_rmdir(const char *path) { return (int)syscall1(SYS_RMDIR, (uint64_t)(uintptr_t)path); }
int64_t sys_getcwd(char *buf, size_t size) { return syscall2(SYS_GETCWD, (uint64_t)(uintptr_t)buf, (uint64_t)size); }
int sys_chdir(const char *path) { return (int)syscall1(SYS_CHDIR, (uint64_t)(uintptr_t)path); }
int sys_getpid(void) { return (int)syscall0(SYS_GETPID); }
int sys_sleep_ms(uint64_t ms) { return (int)syscall1(SYS_SLEEP_MS, ms); }
int sys_spawn(const char *path, const char *const *argv) { return (int)syscall2(SYS_SPAWN, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)argv); }
int sys_waitpid(int pid, int *status_out) { return (int)syscall2(SYS_WAITPID, (uint64_t)(int64_t)pid, (uint64_t)(uintptr_t)status_out); }
uint64_t sys_uptime_ms(void) { return (uint64_t)syscall0(SYS_UPTIME_MS); }
int sys_dup(int oldfd) { return (int)syscall1(SYS_DUP, (uint64_t)(int64_t)oldfd); }
int sys_dup2(int oldfd, int newfd) { return (int)syscall2(SYS_DUP2, (uint64_t)(int64_t)oldfd, (uint64_t)(int64_t)newfd); }
int64_t sys_sysctl(uint32_t cmd) { return syscall1(SYS_SYSCTL, (uint64_t)cmd); }
