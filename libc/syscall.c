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

static inline int64_t syscall4(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    int64_t ret;
    register uint64_t r10 __asm__("r10") = a4;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(num), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline int64_t syscall6(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5, uint64_t a6)
{
    int64_t ret;
    register uint64_t r10 __asm__("r10") = a4;
    register uint64_t r8  __asm__("r8")  = a5;
    register uint64_t r9  __asm__("r9")  = a6;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(num), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory"
    );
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
    sys_exit(main(argc, argv, envp));
}

__attribute__((noreturn))
void sys_exit(int status)
{
    (void)syscall1(SYS_EXIT, (uint64_t)(int64_t)status);
    for (;;) { __asm__ volatile ("pause"); }
}

int64_t sys_read(int fd, void *buf, size_t count)
{
    return syscall3(SYS_READ, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf, (uint64_t)count);
}

int64_t sys_write(int fd, const void *buf, size_t count)
{
    return syscall3(SYS_WRITE, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf, (uint64_t)count);
}

int sys_open(const char *path, uint32_t flags, uint32_t mode)
{
    return (int)syscall3(SYS_OPEN, (uint64_t)(uintptr_t)path, (uint64_t)flags, (uint64_t)mode);
}

int sys_close(int fd) { return (int)syscall1(SYS_CLOSE, (uint64_t)(int64_t)fd); }

int64_t sys_lseek(int fd, int64_t offset, int whence)
{
    return syscall3(SYS_LSEEK, (uint64_t)(int64_t)fd, (uint64_t)offset, (uint64_t)(int64_t)whence);
}

int sys_stat(const char *path, struct eagleos_stat *out)
{
    return (int)syscall2(SYS_STAT, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)out);
}

int sys_fstat(int fd, struct eagleos_stat *out)
{
    return (int)syscall2(SYS_FSTAT, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)out);
}

int sys_readdir(const char *path, size_t index, struct eagleos_dirent *out)
{
    return (int)syscall3(SYS_READDIR, (uint64_t)(uintptr_t)path, (uint64_t)index, (uint64_t)(uintptr_t)out);
}

int sys_getdents(int fd, struct eagleos_dirent *out, size_t max_entries)
{
    return (int)syscall3(SYS_GETDENTS, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)out, (uint64_t)max_entries);
}

int sys_mkdir(const char *path, uint32_t mode)
{
    return (int)syscall2(SYS_MKDIR, (uint64_t)(uintptr_t)path, (uint64_t)mode);
}

int sys_link(const char *oldpath, const char *newpath)
{
    return (int)syscall2(SYS_LINK, (uint64_t)(uintptr_t)oldpath, (uint64_t)(uintptr_t)newpath);
}

int sys_unlink(const char *path) { return (int)syscall1(SYS_UNLINK, (uint64_t)(uintptr_t)path); }
int sys_rmdir(const char *path)  { return (int)syscall1(SYS_RMDIR, (uint64_t)(uintptr_t)path); }

int sys_ftruncate(int fd, uint64_t length)
{
    return (int)syscall2(SYS_FTRUNCATE, (uint64_t)(int64_t)fd, length);
}

int sys_rename(const char *oldpath, const char *newpath)
{
    return (int)syscall2(SYS_RENAME, (uint64_t)(uintptr_t)oldpath, (uint64_t)(uintptr_t)newpath);
}

int sys_openat(int dirfd, const char *path, uint32_t flags, uint32_t mode)
{
    return (int)syscall4(SYS_OPENAT, (uint64_t)(int64_t)dirfd,
                         (uint64_t)(uintptr_t)path, (uint64_t)flags, (uint64_t)mode);
}

int sys_fstatat(int dirfd, const char *path, struct eagleos_stat *out, uint32_t flags)
{
    return (int)syscall4(SYS_FSTATAT, (uint64_t)(int64_t)dirfd,
                         (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)out, (uint64_t)flags);
}

int sys_mkdirat(int dirfd, const char *path, uint32_t mode)
{
    return (int)syscall3(SYS_MKDIRAT, (uint64_t)(int64_t)dirfd,
                         (uint64_t)(uintptr_t)path, (uint64_t)mode);
}

int sys_unlinkat(int dirfd, const char *path, uint32_t flags)
{
    return (int)syscall3(SYS_UNLINKAT, (uint64_t)(int64_t)dirfd,
                         (uint64_t)(uintptr_t)path, (uint64_t)flags);
}

int sys_faccessat(int dirfd, const char *path, int mode, uint32_t flags)
{
    return (int)syscall4(SYS_FACCESSAT, (uint64_t)(int64_t)dirfd,
                         (uint64_t)(uintptr_t)path, (uint64_t)(int64_t)mode, (uint64_t)flags);
}

int sys_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath)
{
    return (int)syscall4(SYS_RENAMEAT, (uint64_t)(int64_t)olddirfd, (uint64_t)(uintptr_t)oldpath,
                         (uint64_t)(int64_t)newdirfd, (uint64_t)(uintptr_t)newpath);
}

int sys_sigprocmask(int how, const uint64_t *new_mask, uint64_t *old_mask)
{
    return (int)syscall3(SYS_SIGPROCMASK, (uint64_t)(int64_t)how,
                         (uint64_t)(uintptr_t)new_mask, (uint64_t)(uintptr_t)old_mask);
}

int sys_setpgid(int pid, int pgid)
{
    return (int)syscall2(SYS_SETPGID, (uint64_t)(int64_t)pid, (uint64_t)(int64_t)pgid);
}

int sys_getpgid(int pid)
{
    return (int)syscall1(SYS_GETPGID, (uint64_t)(int64_t)pid);
}

int64_t sys_getcwd(char *buf, size_t size)
{
    return syscall2(SYS_GETCWD, (uint64_t)(uintptr_t)buf, (uint64_t)size);
}

int sys_chdir(const char *path) { return (int)syscall1(SYS_CHDIR, (uint64_t)(uintptr_t)path); }
int sys_getpid(void)  { return (int)syscall0(SYS_GETPID); }
int sys_getppid(void) { return (int)syscall0(SYS_GETPPID); }
int sys_getuid(void)  { return (int)syscall0(SYS_GETUID); }
int sys_geteuid(void) { return (int)syscall0(SYS_GETEUID); }
int sys_getgid(void)  { return (int)syscall0(SYS_GETGID); }
int sys_getegid(void) { return (int)syscall0(SYS_GETEGID); }
int sys_sleep_ms(uint64_t ms) { return (int)syscall1(SYS_SLEEP_MS, ms); }

int sys_spawn(const char *path, const char *const *argv)
{
    return (int)syscall2(SYS_SPAWN, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)argv);
}

int sys_fork(void) { return (int)syscall0(SYS_FORK); }

int sys_execve(const char *path, const char *const *argv, const char *const *envp)
{
    return (int)syscall3(SYS_EXECVE, (uint64_t)(uintptr_t)path,
                         (uint64_t)(uintptr_t)argv, (uint64_t)(uintptr_t)envp);
}

int sys_waitpid_flags(int pid, int *status_out, uint32_t flags)
{
    return (int)syscall3(SYS_WAITPID, (uint64_t)(int64_t)pid, (uint64_t)(uintptr_t)status_out, (uint64_t)flags);
}

int sys_waitpid(int pid, int *status_out)
{
    return sys_waitpid_flags(pid, status_out, 0U);
}

int sys_pipe(int fds[2])
{
    return (int)syscall1(SYS_PIPE, (uint64_t)(uintptr_t)fds);
}

void *sys_brk(void *addr)
{
    int64_t ret = syscall1(SYS_BRK, (uint64_t)(uintptr_t)addr);
    return (ret < 0) ? NULL : (void *)(uintptr_t)ret;
}

void *sys_mmap_file(void *addr, size_t len, uint32_t prot, uint32_t flags, int fd, int64_t offset)
{
    int64_t ret = syscall6(SYS_MMAP, (uint64_t)(uintptr_t)addr, (uint64_t)len,
                           (uint64_t)prot, (uint64_t)flags,
                           (uint64_t)(int64_t)fd, (uint64_t)offset);
    return (ret < 0) ? NULL : (void *)(uintptr_t)ret;
}

void *sys_mmap(void *addr, size_t len, uint32_t prot, uint32_t flags)
{
    return sys_mmap_file(addr, len, prot, flags, -1, 0);
}

int sys_munmap(void *addr, size_t len)
{
    return (int)syscall2(SYS_MUNMAP, (uint64_t)(uintptr_t)addr, (uint64_t)len);
}

int sys_mprotect(void *addr, size_t len, uint32_t prot)
{
    return (int)syscall3(SYS_MPROTECT, (uint64_t)(uintptr_t)addr, (uint64_t)len, (uint64_t)prot);
}

int sys_kill(int pid, int sig)
{
    return (int)syscall2(SYS_KILL, (uint64_t)(int64_t)pid, (uint64_t)(int64_t)sig);
}

int sys_sigaction(int sig, uint64_t handler)
{
    return (int)syscall2(SYS_SIGACTION, (uint64_t)(int64_t)sig, handler);
}

int sys_ioctl(int fd, uint32_t req, void *arg)
{
    return (int)syscall3(SYS_IOCTL, (uint64_t)(int64_t)fd, (uint64_t)req, (uint64_t)(uintptr_t)arg);
}

int sys_fcntl(int fd, int cmd, uint64_t arg)
{
    return (int)syscall3(SYS_FCNTL, (uint64_t)(int64_t)fd, (uint64_t)(int64_t)cmd, arg);
}

int sys_tcb_set(void *pointer)
{
    return (int)syscall1(SYS_TCB_SET, (uint64_t)(uintptr_t)pointer);
}

int sys_clock_gettime(int clock_id, struct eagleos_timespec *ts)
{
    return (int)syscall2(SYS_CLOCK_GETTIME, (uint64_t)(int64_t)clock_id, (uint64_t)(uintptr_t)ts);
}

int sys_uname(struct eagleos_utsname *out)
{
    return (int)syscall1(SYS_UNAME, (uint64_t)(uintptr_t)out);
}

int sys_access(const char *path, int mode)
{
    return (int)syscall2(SYS_ACCESS, (uint64_t)(uintptr_t)path, (uint64_t)(int64_t)mode);
}

int sys_isatty(int fd)
{
    return (int)syscall1(SYS_ISATTY, (uint64_t)(int64_t)fd);
}

uint64_t sys_uptime_ms(void) { return (uint64_t)syscall0(SYS_UPTIME_MS); }
int sys_dup(int oldfd) { return (int)syscall1(SYS_DUP, (uint64_t)(int64_t)oldfd); }
int sys_dup2(int oldfd, int newfd) { return (int)syscall2(SYS_DUP2, (uint64_t)(int64_t)oldfd, (uint64_t)(int64_t)newfd); }
int64_t sys_sysctl(uint32_t cmd) { return syscall1(SYS_SYSCTL, (uint64_t)cmd); }

int sys_gettid(void) { return (int)syscall0(SYS_GETTID); }

int sys_futex_wait(volatile int *addr, int expected, const struct eagleos_timespec *timeout)
{
    return (int)syscall3(SYS_FUTEX_WAIT, (uint64_t)(uintptr_t)addr,
                         (uint64_t)(int64_t)expected, (uint64_t)(uintptr_t)timeout);
}

int sys_futex_wake(volatile int *addr, int max_wake)
{
    return (int)syscall2(SYS_FUTEX_WAKE, (uint64_t)(uintptr_t)addr, (uint64_t)(int64_t)max_wake);
}

int sys_socket(int domain, int type, int protocol)
{
    return (int)syscall3(SYS_SOCKET, (uint64_t)(int64_t)domain,
                         (uint64_t)(int64_t)type, (uint64_t)(int64_t)protocol);
}

int sys_bind(int fd, const void *addr, size_t addrlen)
{
    return (int)syscall3(SYS_BIND, (uint64_t)(int64_t)fd,
                         (uint64_t)(uintptr_t)addr, (uint64_t)addrlen);
}

int sys_listen(int fd, int backlog)
{
    return (int)syscall2(SYS_LISTEN, (uint64_t)(int64_t)fd, (uint64_t)(int64_t)backlog);
}

int sys_accept(int fd, void *addr, uint32_t *addrlen, uint32_t flags)
{
    return (int)syscall4(SYS_ACCEPT, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)addr,
                         (uint64_t)(uintptr_t)addrlen, (uint64_t)flags);
}

int sys_connect(int fd, const void *addr, size_t addrlen)
{
    return (int)syscall3(SYS_CONNECT, (uint64_t)(int64_t)fd,
                         (uint64_t)(uintptr_t)addr, (uint64_t)addrlen);
}

int sys_socketpair(int domain, int type, int protocol, int fds[2])
{
    return (int)syscall4(SYS_SOCKETPAIR, (uint64_t)(int64_t)domain,
                         (uint64_t)(int64_t)type, (uint64_t)(int64_t)protocol,
                         (uint64_t)(uintptr_t)fds);
}

int sys_shutdown(int fd, int how)
{
    return (int)syscall2(SYS_SHUTDOWN, (uint64_t)(int64_t)fd, (uint64_t)(int64_t)how);
}

int sys_poll(struct eagleos_pollfd *fds, size_t nfds, int timeout_ms)
{
    return (int)syscall3(SYS_POLL, (uint64_t)(uintptr_t)fds,
                         (uint64_t)nfds, (uint64_t)(int64_t)timeout_ms);
}

int sys_net_info(uint32_t index, struct eagleos_net_info *out)
{
    return (int)syscall2(SYS_NET_INFO, (uint64_t)index, (uint64_t)(uintptr_t)out);
}

int sys_net_config(const struct eagleos_net_config *cfg)
{
    return (int)syscall1(SYS_NET_CONFIG, (uint64_t)(uintptr_t)cfg);
}

int sys_net_ping(struct eagleos_ping_req *req)
{
    return (int)syscall1(SYS_NET_PING, (uint64_t)(uintptr_t)req);
}

int64_t sys_sendto(int fd, const void *buf, size_t len, uint32_t flags, const void *addr, size_t addrlen)
{
    return syscall6(SYS_SENDTO, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf,
                    (uint64_t)len, (uint64_t)flags, (uint64_t)(uintptr_t)addr, (uint64_t)addrlen);
}

int64_t sys_recvfrom(int fd, void *buf, size_t len, uint32_t flags, void *addr, uint32_t *addrlen)
{
    return syscall6(SYS_RECVFROM, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf,
                    (uint64_t)len, (uint64_t)flags, (uint64_t)(uintptr_t)addr, (uint64_t)(uintptr_t)addrlen);
}

int sys_getsockname(int fd, void *addr, uint32_t *addrlen)
{
    return (int)syscall3(SYS_GETSOCKNAME, (uint64_t)(int64_t)fd,
                         (uint64_t)(uintptr_t)addr, (uint64_t)(uintptr_t)addrlen);
}

int sys_getpeername(int fd, void *addr, uint32_t *addrlen)
{
    return (int)syscall3(SYS_GETPEERNAME, (uint64_t)(int64_t)fd,
                         (uint64_t)(uintptr_t)addr, (uint64_t)(uintptr_t)addrlen);
}

int sys_setsockopt(int fd, int level, int optname, const void *optval, size_t optlen)
{
    return (int)syscall6(SYS_SETSOCKOPT, (uint64_t)(int64_t)fd, (uint64_t)(int64_t)level,
                         (uint64_t)(int64_t)optname, (uint64_t)(uintptr_t)optval,
                         (uint64_t)optlen, 0ULL);
}

int sys_getsockopt(int fd, int level, int optname, void *optval, uint32_t *optlen)
{
    return (int)syscall6(SYS_GETSOCKOPT, (uint64_t)(int64_t)fd, (uint64_t)(int64_t)level,
                         (uint64_t)(int64_t)optname, (uint64_t)(uintptr_t)optval,
                         (uint64_t)(uintptr_t)optlen, 0ULL);
}

int sys_umount(const char *path, uint32_t flags)
{
    return (int)syscall2(SYS_UMOUNT, (uint64_t)(uintptr_t)path, (uint64_t)flags);
}

int64_t sys_getrandom(void *buf, size_t len, uint32_t flags)
{
    return syscall3(SYS_GETRANDOM, (uint64_t)(uintptr_t)buf, (uint64_t)len, (uint64_t)flags);
}

int sys_clock_settime(int clock_id, const struct eagleos_timespec *ts)
{
    return (int)syscall2(SYS_CLOCK_SETTIME, (uint64_t)(int64_t)clock_id, (uint64_t)(uintptr_t)ts);
}
