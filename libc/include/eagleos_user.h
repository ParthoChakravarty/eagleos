#ifndef EAGLEOS_USER_H
#define EAGLEOS_USER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <eagleos/errno.h>
#include <eagleos/syscall.h>

extern const char *__eagleos_execfn;

/* Syscall wrappers (v0.10.0 ABI: 0..77) */
__attribute__((noreturn)) void sys_exit(int status);
int64_t sys_read(int fd, void *buf, size_t count);
int64_t sys_write(int fd, const void *buf, size_t count);
int sys_open(const char *path, uint32_t flags, uint32_t mode);
int sys_close(int fd);
int64_t sys_lseek(int fd, int64_t offset, int whence);
int sys_stat(const char *path, struct eagleos_stat *out);
int sys_fstat(int fd, struct eagleos_stat *out);
int sys_readdir(const char *path, size_t index, struct eagleos_dirent *out);
int sys_getdents(int fd, struct eagleos_dirent *out, size_t max_entries);
int sys_mkdir(const char *path, uint32_t mode);
int sys_link(const char *oldpath, const char *newpath);
int sys_unlink(const char *path);
int sys_rmdir(const char *path);
int sys_ftruncate(int fd, uint64_t length);
int sys_rename(const char *oldpath, const char *newpath);
int sys_openat(int dirfd, const char *path, uint32_t flags, uint32_t mode);
int sys_fstatat(int dirfd, const char *path, struct eagleos_stat *out, uint32_t flags);
int sys_mkdirat(int dirfd, const char *path, uint32_t mode);
int sys_unlinkat(int dirfd, const char *path, uint32_t flags);
int sys_faccessat(int dirfd, const char *path, int mode, uint32_t flags);
int sys_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath);
int sys_sigprocmask(int how, const uint64_t *new_mask, uint64_t *old_mask);
int sys_setpgid(int pid, int pgid);
int sys_getpgid(int pid);
int sys_gettid(void);
int sys_futex_wait(volatile int *addr, int expected, const struct eagleos_timespec *timeout);
int sys_futex_wake(volatile int *addr, int max_wake);
int sys_socket(int domain, int type, int protocol);
int sys_bind(int fd, const void *addr, size_t addrlen);
int sys_listen(int fd, int backlog);
int sys_accept(int fd, void *addr, uint32_t *addrlen, uint32_t flags);
int sys_connect(int fd, const void *addr, size_t addrlen);
int sys_socketpair(int domain, int type, int protocol, int fds[2]);
int sys_shutdown(int fd, int how);
int sys_poll(struct eagleos_pollfd *fds, size_t nfds, int timeout_ms);
int sys_net_info(uint32_t index, struct eagleos_net_info *out);
int sys_net_config(const struct eagleos_net_config *cfg);
int sys_net_ping(struct eagleos_ping_req *req);
int64_t sys_sendto(int fd, const void *buf, size_t len, uint32_t flags, const void *addr, size_t addrlen);
int64_t sys_recvfrom(int fd, void *buf, size_t len, uint32_t flags, void *addr, uint32_t *addrlen);
int sys_getsockname(int fd, void *addr, uint32_t *addrlen);
int sys_getpeername(int fd, void *addr, uint32_t *addrlen);
int sys_setsockopt(int fd, int level, int optname, const void *optval, size_t optlen);
int sys_getsockopt(int fd, int level, int optname, void *optval, uint32_t *optlen);
int64_t sys_getcwd(char *buf, size_t size);
int sys_chdir(const char *path);
int sys_getpid(void);
int sys_getppid(void);
int sys_getuid(void);
int sys_geteuid(void);
int sys_getgid(void);
int sys_getegid(void);
int sys_sleep_ms(uint64_t ms);
int sys_spawn(const char *path, const char *const *argv);
int sys_fork(void);
int sys_execve(const char *path, const char *const *argv, const char *const *envp);
int sys_waitpid(int pid, int *status_out);
int sys_waitpid_flags(int pid, int *status_out, uint32_t flags);
int sys_pipe(int fds[2]);
void *sys_brk(void *addr);
void *sys_mmap(void *addr, size_t len, uint32_t prot, uint32_t flags);
void *sys_mmap_file(void *addr, size_t len, uint32_t prot, uint32_t flags, int fd, int64_t offset);
int sys_munmap(void *addr, size_t len);
int sys_mprotect(void *addr, size_t len, uint32_t prot);
int sys_kill(int pid, int sig);
int sys_sigaction(int sig, uint64_t handler);
int sys_ioctl(int fd, uint32_t req, void *arg);
int sys_fcntl(int fd, int cmd, uint64_t arg);
int sys_tcb_set(void *pointer);
int sys_clock_gettime(int clock_id, struct eagleos_timespec *ts);
int sys_uname(struct eagleos_utsname *out);
int sys_access(const char *path, int mode);
int sys_isatty(int fd);
uint64_t sys_uptime_ms(void);
int sys_dup(int oldfd);
int sys_dup2(int oldfd, int newfd);
int64_t sys_sysctl(uint32_t cmd);
int sys_umount(const char *path, uint32_t flags);
int64_t sys_getrandom(void *buf, size_t len, uint32_t flags);
int sys_clock_settime(int clock_id, const struct eagleos_timespec *ts);

/* User-space heap allocator (backed by sys_brk) */
void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void free(void *ptr);

/* String & memory helpers */
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int value, size_t n);
int memcmp(const void *left, const void *right, size_t n);
size_t strlen(const char *s);
int strcmp(const char *left, const char *right);
int strncmp(const char *left, const char *right, size_t n);
size_t strlcpy(char *dst, const char *src, size_t size);
const char *strchr(const char *s, int c);

/* Console I/O helpers */
void putc_fd(int fd, char c);
void write_str_fd(int fd, const char *s);
void print(const char *s);
void println(const char *s);
void print_u64(uint64_t value);
void print_i64(int64_t value);
void print_octal_mode(uint32_t mode);
const char *strerror_code(int err);
void print_err(const char *prog, const char *target, int rc);
uint64_t parse_u64_str(const char *s, bool *ok_out);

#endif
