#include <signal.h>
#include <bits/ensure.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/debug.hpp>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/socket.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <eagleos/syscall.h>

namespace {

inline int64_t raw_syscall0(uint64_t num) {
    int64_t ret;
    asm volatile("syscall" : "=a"(ret) : "a"(num) : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall1(uint64_t num, uint64_t a1) {
    int64_t ret;
    asm volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1) : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall2(uint64_t num, uint64_t a1, uint64_t a2) {
    int64_t ret;
    asm volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall3(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3) {
    int64_t ret;
    asm volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall4(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    int64_t ret;
    register uint64_t r10 asm("r10") = a4;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(num), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                 : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall6(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6) {
    int64_t ret;
    register uint64_t r10 asm("r10") = a4;
    register uint64_t r8 asm("r8") = a5;
    register uint64_t r9 asm("r9") = a6;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(num), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory");
    return ret;
}

void translate_stat(const eagleos_stat &src, struct stat *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->st_ino = src.st_ino;
    dst->st_nlink = src.st_nlink;
    dst->st_size = static_cast<off_t>(src.st_size);
    dst->st_mtim.tv_sec = static_cast<time_t>(src.st_mtime_sec);
    dst->st_atim.tv_sec = static_cast<time_t>(src.st_mtime_sec);
    dst->st_ctim.tv_sec = static_cast<time_t>(src.st_mtime_sec);
    dst->st_blksize = 4096;
    dst->st_blocks = (dst->st_size + 511) / 512;

    mode_t ftype = S_IFREG;
    if (src.st_type == EAGLEOS_TYPE_DIR) ftype = S_IFDIR;
    else if (src.st_type == EAGLEOS_TYPE_CHARDEV) ftype = S_IFCHR;
    else if (src.st_type == EAGLEOS_TYPE_PIPE) ftype = S_IFIFO;
    else if (src.st_type == EAGLEOS_TYPE_SOCKET) ftype = S_IFSOCK;
    dst->st_mode = ftype | (src.st_mode & 07777U);
}

} // namespace

namespace mlibc {

#if defined(MLIBC_BUILDING_RTLD) || defined(MLIBC_BUILDING_RTDL) || !defined(MLIBC_STATIC_BUILD)

void sys_libc_log(const char *message) {
    size_t len = 0;
    while (message[len] != '\0') len++;
    raw_syscall3(SYS_WRITE, 2, reinterpret_cast<uint64_t>(message), len);
    const char nl = '\n';
    raw_syscall3(SYS_WRITE, 2, reinterpret_cast<uint64_t>(&nl), 1);
}

[[noreturn]] void sys_libc_panic() {
    sys_libc_log("mlibc: fatal panic in EagleOS process");
    raw_syscall1(SYS_EXIT, 127);
    __builtin_unreachable();
}

[[noreturn]] void sys_exit(int status) {
    raw_syscall1(SYS_EXIT, static_cast<uint64_t>(static_cast<int64_t>(status)));
    __builtin_unreachable();
}

int sys_tcb_set(void *pointer) {
    int64_t rc = raw_syscall1(SYS_TCB_SET, reinterpret_cast<uint64_t>(pointer));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_futex_tid() {
    return static_cast<int>(raw_syscall0(SYS_GETTID));
}

int sys_futex_wait(int *pointer, int expected, const struct timespec *time) {
    eagleos_timespec ets;
    uint64_t ts_ptr = 0;
    if (time) {
        ets.tv_sec = static_cast<int64_t>(time->tv_sec);
        ets.tv_nsec = static_cast<int64_t>(time->tv_nsec);
        ts_ptr = reinterpret_cast<uint64_t>(&ets);
    }
    int64_t rc = raw_syscall3(SYS_FUTEX_WAIT, reinterpret_cast<uint64_t>(pointer),
                              static_cast<uint64_t>(static_cast<int64_t>(expected)), ts_ptr);
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_futex_wake(int *pointer) {
    int64_t rc = raw_syscall2(SYS_FUTEX_WAKE, reinterpret_cast<uint64_t>(pointer), 0x7FFFFFFFULL);
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_anon_allocate(size_t size, void **pointer) {
    int64_t rc = raw_syscall6(
        SYS_MMAP, 0, size,
        EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
        EAGLEOS_MAP_PRIVATE | EAGLEOS_MAP_ANONYMOUS,
        static_cast<uint64_t>(-1LL), 0
    );
    if (rc < 0) return static_cast<int>(-rc);
    *pointer = reinterpret_cast<void *>(rc);
    return 0;
}

int sys_anon_free(void *pointer, size_t size) {
    int64_t rc = raw_syscall2(SYS_MUNMAP, reinterpret_cast<uint64_t>(pointer), size);
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_vm_map(void *hint, size_t size, int prot, int flags, int fd, off_t offset, void **window) {
    int64_t rc = raw_syscall6(
        SYS_MMAP,
        reinterpret_cast<uint64_t>(hint),
        size,
        static_cast<uint64_t>(prot),
        static_cast<uint64_t>(flags),
        static_cast<uint64_t>(static_cast<int64_t>(fd)),
        static_cast<uint64_t>(offset)
    );
    if (rc < 0) return static_cast<int>(-rc);
    *window = reinterpret_cast<void *>(rc);
    return 0;
}

int sys_vm_unmap(void *pointer, size_t size) {
    int64_t rc = raw_syscall2(SYS_MUNMAP, reinterpret_cast<uint64_t>(pointer), size);
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_vm_protect(void *pointer, size_t size, int prot) {
    int64_t rc = raw_syscall3(SYS_MPROTECT, reinterpret_cast<uint64_t>(pointer),
                              size, static_cast<uint64_t>(prot));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_open(const char *pathname, int flags, mode_t mode, int *fd) {
    int64_t rc = raw_syscall3(SYS_OPEN, reinterpret_cast<uint64_t>(pathname),
                              static_cast<uint64_t>(flags), static_cast<uint64_t>(mode));
    if (rc < 0) return static_cast<int>(-rc);
    *fd = static_cast<int>(rc);
    return 0;
}

int sys_close(int fd) {
    int64_t rc = raw_syscall1(SYS_CLOSE, static_cast<uint64_t>(fd));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_read(int fd, void *buf, size_t count, ssize_t *bytes_read) {
    int64_t rc = raw_syscall3(SYS_READ, static_cast<uint64_t>(fd),
                              reinterpret_cast<uint64_t>(buf), count);
    if (rc < 0) return static_cast<int>(-rc);
    *bytes_read = static_cast<ssize_t>(rc);
    return 0;
}

int sys_seek(int fd, off_t offset, int whence, off_t *new_offset) {
    int64_t rc = raw_syscall3(SYS_LSEEK, static_cast<uint64_t>(fd),
                              static_cast<uint64_t>(offset), static_cast<uint64_t>(whence));
    if (rc < 0) return static_cast<int>(-rc);
    *new_offset = static_cast<off_t>(rc);
    return 0;
}

int sys_stat(fsfd_target fsfdt, int fd, const char *path, int flags, struct stat *statbuf) {
    eagleos_stat est;
    int64_t rc = -EINVAL;
    if (fsfdt == fsfd_target::fd) {
        rc = raw_syscall2(SYS_FSTAT, static_cast<uint64_t>(fd), reinterpret_cast<uint64_t>(&est));
    } else if (fsfdt == fsfd_target::path) {
        rc = raw_syscall2(SYS_STAT, reinterpret_cast<uint64_t>(path), reinterpret_cast<uint64_t>(&est));
    } else if (fsfdt == fsfd_target::fd_path) {
        rc = raw_syscall4(SYS_FSTATAT,
                          static_cast<uint64_t>(static_cast<int64_t>(fd)),
                          reinterpret_cast<uint64_t>(path ? path : ""),
                          reinterpret_cast<uint64_t>(&est),
                          static_cast<uint64_t>(flags));
    } else {
        return ENOSYS;
    }
    if (rc < 0) return static_cast<int>(-rc);
    translate_stat(est, statbuf);
    return 0;
}

#endif // MLIBC_BUILDING_RTLD || !MLIBC_STATIC_BUILD

#if !defined(MLIBC_BUILDING_RTLD) && !defined(MLIBC_BUILDING_RTDL)

int sys_openat(int dirfd, const char *path, int flags, mode_t mode, int *fd) {
    int64_t rc = raw_syscall4(SYS_OPENAT,
                              static_cast<uint64_t>(static_cast<int64_t>(dirfd)),
                              reinterpret_cast<uint64_t>(path),
                              static_cast<uint64_t>(flags),
                              static_cast<uint64_t>(mode));
    if (rc < 0) return static_cast<int>(-rc);
    *fd = static_cast<int>(rc);
    return 0;
}

int sys_open_dir(const char *path, int *handle) {
    return sys_open(path, EAGLEOS_O_RDONLY | EAGLEOS_O_DIRECTORY, 0, handle);
}

int sys_read_entries(int handle, void *buffer, size_t max_size, size_t *bytes_read) {
    if (max_size < sizeof(struct dirent)) {
        return EINVAL;
    }

    eagleos_dirent kent;
    int64_t n = raw_syscall3(SYS_GETDENTS, static_cast<uint64_t>(handle),
                             reinterpret_cast<uint64_t>(&kent), 1);
    if (n < 0) return static_cast<int>(-n);
    if (n == 0) {
        *bytes_read = 0;
        return 0;
    }

    auto *out = reinterpret_cast<struct dirent *>(buffer);
    memset(out, 0, sizeof(*out));
    out->d_ino = kent.ino;
    out->d_off = 0;
    out->d_reclen = static_cast<unsigned short>(sizeof(struct dirent));
    if (kent.type == EAGLEOS_TYPE_DIR) out->d_type = DT_DIR;
    else if (kent.type == EAGLEOS_TYPE_CHARDEV) out->d_type = DT_CHR;
    else if (kent.type == EAGLEOS_TYPE_PIPE) out->d_type = DT_FIFO;
    else out->d_type = DT_REG;

    size_t nlen = strlen(kent.name);
    if (nlen >= sizeof(out->d_name)) nlen = sizeof(out->d_name) - 1;
    memcpy(out->d_name, kent.name, nlen);
    out->d_name[nlen] = '\0';

    *bytes_read = sizeof(struct dirent);
    return 0;
}

int sys_write(int fd, const void *buf, size_t count, ssize_t *bytes_written) {
    int64_t rc = raw_syscall3(SYS_WRITE, static_cast<uint64_t>(fd),
                              reinterpret_cast<uint64_t>(buf), count);
    if (rc < 0) return static_cast<int>(-rc);
    *bytes_written = static_cast<ssize_t>(rc);
    return 0;
}

int sys_tcgetattr(int fd, struct termios *attr) {
    eagleos_termios et{};
    int64_t rc = raw_syscall3(SYS_IOCTL, static_cast<uint64_t>(fd),
                              EAGLEOS_TCGETS, reinterpret_cast<uint64_t>(&et));
    if (rc < 0) return static_cast<int>(-rc);
    memset(attr, 0, sizeof(*attr));
    if (et.c_lflag & EAGLEOS_ISIG)   attr->c_lflag |= ISIG;
    if (et.c_lflag & EAGLEOS_ICANON) attr->c_lflag |= ICANON;
    if (et.c_lflag & EAGLEOS_ECHO)   attr->c_lflag |= ECHO;
    if (et.c_cc_vtime_vmin & EAGLEOS_TERMIOS_EXT) {
        if (et.c_oflag & EAGLEOS_OPOST) attr->c_oflag |= OPOST;
        if (et.c_oflag & EAGLEOS_ONLCR) attr->c_oflag |= ONLCR;
        if (et.c_iflag & EAGLEOS_ICRNL) attr->c_iflag |= ICRNL;
        attr->c_cc[VMIN]  = static_cast<cc_t>(et.c_cc_vtime_vmin & 0xFFU);
        attr->c_cc[VTIME] = static_cast<cc_t>((et.c_cc_vtime_vmin >> 8) & 0xFFU);
    } else {
        attr->c_oflag |= (OPOST | ONLCR);
        attr->c_iflag |= ICRNL;
        attr->c_cc[VMIN]  = 1;
        attr->c_cc[VTIME] = 0;
    }
    return 0;
}

int sys_tcsetattr(int fd, int, const struct termios *attr) {
    eagleos_termios et{};
    if (attr->c_lflag & ISIG)   et.c_lflag |= EAGLEOS_ISIG;
    if (attr->c_lflag & ICANON) et.c_lflag |= EAGLEOS_ICANON;
    if (attr->c_lflag & ECHO)   et.c_lflag |= EAGLEOS_ECHO;
    if (attr->c_oflag & OPOST)  et.c_oflag |= EAGLEOS_OPOST;
    if (attr->c_oflag & ONLCR)  et.c_oflag |= EAGLEOS_ONLCR;
    if (attr->c_iflag & ICRNL)  et.c_iflag |= EAGLEOS_ICRNL;
    et.c_cc_vtime_vmin = EAGLEOS_TERMIOS_EXT |
                         (static_cast<uint32_t>(attr->c_cc[VMIN]) & 0xFFU) |
                         ((static_cast<uint32_t>(attr->c_cc[VTIME]) & 0xFFU) << 8);
    int64_t rc = raw_syscall3(SYS_IOCTL, static_cast<uint64_t>(fd),
                              EAGLEOS_TCSETS, reinterpret_cast<uint64_t>(&et));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_ioctl(int fd, unsigned long request, void *arg, int *result) {
    int64_t rc = raw_syscall3(SYS_IOCTL, static_cast<uint64_t>(fd),
                              static_cast<uint64_t>(request), reinterpret_cast<uint64_t>(arg));
    if (rc < 0) return static_cast<int>(-rc);
    if (result) *result = static_cast<int>(rc);
    return 0;
}

int sys_isatty(int fd) {
    int64_t rc = raw_syscall1(SYS_ISATTY, static_cast<uint64_t>(fd));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_fcntl(int fd, int request, va_list args, int *result) {
    uint64_t arg = 0;
    if (request == F_DUPFD || request == F_DUPFD_CLOEXEC ||
        request == F_SETFD || request == F_SETFL) {
        arg = static_cast<uint64_t>(va_arg(args, int));
    }
    int64_t rc = raw_syscall3(SYS_FCNTL, static_cast<uint64_t>(fd),
                              static_cast<uint64_t>(request), arg);
    if (rc < 0) return static_cast<int>(-rc);
    if (result) *result = static_cast<int>(rc);
    return 0;
}

int sys_dup(int fd, int, int *newfd) {
    int64_t rc = raw_syscall1(SYS_DUP, static_cast<uint64_t>(fd));
    if (rc < 0) return static_cast<int>(-rc);
    *newfd = static_cast<int>(rc);
    return 0;
}

int sys_dup2(int fd, int, int newfd) {
    int64_t rc = raw_syscall2(SYS_DUP2, static_cast<uint64_t>(fd), static_cast<uint64_t>(newfd));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_pipe(int *fds, int) {
    int64_t rc = raw_syscall1(SYS_PIPE, reinterpret_cast<uint64_t>(fds));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_fork(pid_t *child) {
    int64_t rc = raw_syscall0(SYS_FORK);
    if (rc < 0) return static_cast<int>(-rc);
    *child = static_cast<pid_t>(rc);
    return 0;
}

int sys_execve(const char *path, char *const argv[], char *const envp[]) {
    int64_t rc = raw_syscall3(SYS_EXECVE, reinterpret_cast<uint64_t>(path),
                              reinterpret_cast<uint64_t>(argv),
                              reinterpret_cast<uint64_t>(envp));
    return static_cast<int>(-rc);
}

int sys_waitpid(pid_t pid, int *status, int flags, struct rusage *, pid_t *ret_pid) {
    int raw_status = 0;
    int64_t rc = raw_syscall3(SYS_WAITPID, static_cast<uint64_t>(static_cast<int64_t>(pid)),
                              reinterpret_cast<uint64_t>(&raw_status), static_cast<uint64_t>(flags));
    if (rc < 0) return static_cast<int>(-rc);
    if (status) {
        *status = (raw_status > 128) ? (raw_status - 128) : ((raw_status & 0xFF) << 8);
    }
    *ret_pid = static_cast<pid_t>(rc);
    return 0;
}

pid_t sys_getpid()  { return static_cast<pid_t>(raw_syscall0(SYS_GETPID)); }
pid_t sys_getppid() { return static_cast<pid_t>(raw_syscall0(SYS_GETPPID)); }
uid_t sys_getuid()  { return static_cast<uid_t>(raw_syscall0(SYS_GETUID)); }
uid_t sys_geteuid() { return static_cast<uid_t>(raw_syscall0(SYS_GETEUID)); }
gid_t sys_getgid()  { return static_cast<gid_t>(raw_syscall0(SYS_GETGID)); }
gid_t sys_getegid() { return static_cast<gid_t>(raw_syscall0(SYS_GETEGID)); }

int sys_getpgid(pid_t pid, pid_t *pgid) {
    int64_t rc = raw_syscall1(SYS_GETPGID, static_cast<uint64_t>(static_cast<int64_t>(pid)));
    if (rc < 0) return static_cast<int>(-rc);
    if (pgid) *pgid = static_cast<pid_t>(rc);
    return 0;
}

int sys_setpgid(pid_t pid, pid_t pgid) {
    int64_t rc = raw_syscall2(SYS_SETPGID,
                              static_cast<uint64_t>(static_cast<int64_t>(pid)),
                              static_cast<uint64_t>(static_cast<int64_t>(pgid)));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_getcwd(char *buffer, size_t size) {
    int64_t rc = raw_syscall2(SYS_GETCWD, reinterpret_cast<uint64_t>(buffer), size);
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_chdir(const char *path) {
    int64_t rc = raw_syscall1(SYS_CHDIR, reinterpret_cast<uint64_t>(path));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_mkdir(const char *path, mode_t mode) {
    int64_t rc = raw_syscall2(SYS_MKDIR, reinterpret_cast<uint64_t>(path), static_cast<uint64_t>(mode));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_rmdir(const char *path) {
    int64_t rc = raw_syscall1(SYS_RMDIR, reinterpret_cast<uint64_t>(path));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_mkdirat(int dirfd, const char *path, mode_t mode) {
    int64_t rc = raw_syscall3(SYS_MKDIRAT,
                              static_cast<uint64_t>(static_cast<int64_t>(dirfd)),
                              reinterpret_cast<uint64_t>(path),
                              static_cast<uint64_t>(mode));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_unlinkat(int dirfd, const char *path, int flags) {
    int64_t rc = raw_syscall3(SYS_UNLINKAT,
                              static_cast<uint64_t>(static_cast<int64_t>(dirfd)),
                              reinterpret_cast<uint64_t>(path),
                              static_cast<uint64_t>(flags));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_faccessat(int dirfd, const char *pathname, int mode, int flags) {
    int64_t rc = raw_syscall4(SYS_FACCESSAT,
                              static_cast<uint64_t>(static_cast<int64_t>(dirfd)),
                              reinterpret_cast<uint64_t>(pathname),
                              static_cast<uint64_t>(static_cast<int64_t>(mode)),
                              static_cast<uint64_t>(flags));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_link(const char *old_path, const char *new_path) {
    int64_t rc = raw_syscall2(SYS_LINK, reinterpret_cast<uint64_t>(old_path),
                              reinterpret_cast<uint64_t>(new_path));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_access(const char *path, int mode) {
    int64_t rc = raw_syscall2(SYS_ACCESS, reinterpret_cast<uint64_t>(path), static_cast<uint64_t>(mode));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_kill(int pid, int sig) {
    int64_t rc = raw_syscall2(SYS_KILL,
                              static_cast<uint64_t>(static_cast<int64_t>(pid)),
                              static_cast<uint64_t>(static_cast<int64_t>(sig)));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_clock_get(int clock, time_t *secs, long *nanos) {
    eagleos_timespec ts;
    int64_t rc = raw_syscall2(SYS_CLOCK_GETTIME, static_cast<uint64_t>(clock),
                              reinterpret_cast<uint64_t>(&ts));
    if (rc < 0) return static_cast<int>(-rc);
    *secs = static_cast<time_t>(ts.tv_sec);
    *nanos = static_cast<long>(ts.tv_nsec);
    return 0;
}

int sys_getentropy(void *buffer, size_t length) {
    if (!buffer && length > 0) return EFAULT;
    uint8_t *dst = static_cast<uint8_t *>(buffer);
    size_t done = 0;
    while (done < length) {
        int64_t rc = raw_syscall3(SYS_GETRANDOM,
                                  reinterpret_cast<uint64_t>(dst + done),
                                  static_cast<uint64_t>(length - done), 0ULL);
        if (rc < 0) return static_cast<int>(-rc);
        if (rc == 0) return EIO;
        done += static_cast<size_t>(rc);
    }
    return 0;
}

int sys_sleep(time_t *secs, long *nanos) {
    uint64_t ms = static_cast<uint64_t>(*secs) * 1000ULL +
                  static_cast<uint64_t>(*nanos) / 1000000ULL;
    raw_syscall1(SYS_SLEEP_MS, ms);
    *secs = 0;
    *nanos = 0;
    return 0;
}

int sys_uname(struct utsname *buf) {
    eagleos_utsname u;
    int64_t rc = raw_syscall1(SYS_UNAME, reinterpret_cast<uint64_t>(&u));
    if (rc < 0) return static_cast<int>(-rc);
    memset(buf, 0, sizeof(*buf));
    memcpy(buf->sysname, u.sysname, sizeof(buf->sysname) < sizeof(u.sysname) ? sizeof(buf->sysname) : sizeof(u.sysname));
    memcpy(buf->nodename, u.nodename, sizeof(buf->nodename) < sizeof(u.nodename) ? sizeof(buf->nodename) : sizeof(u.nodename));
    memcpy(buf->release, u.release, sizeof(buf->release) < sizeof(u.release) ? sizeof(buf->release) : sizeof(u.release));
    memcpy(buf->version, u.version, sizeof(buf->version) < sizeof(u.version) ? sizeof(buf->version) : sizeof(u.version));
    memcpy(buf->machine, u.machine, sizeof(buf->machine) < sizeof(u.machine) ? sizeof(buf->machine) : sizeof(u.machine));
    return 0;
}

int sys_umask(mode_t mode, mode_t *old) {
    static mode_t current_umask = 022;
    if (old) {
        *old = current_umask;
    }
    current_umask = mode & 0777;
    return 0;
}

int sys_sigaction(int signum, const struct sigaction *__restrict act,
                  struct sigaction *__restrict oldact) {
    static struct sigaction saved_actions[65] = {};
    if (signum < 1 || signum >= 65) {
        return EINVAL;
    }
    if (oldact) {
        *oldact = saved_actions[signum];
    }
    if (act) {
        if (signum == SIGKILL || signum == SIGSTOP) {
            return EINVAL;
        }
        uint64_t handler = (act->sa_handler == SIG_IGN) ? 1ULL : 0ULL;
        int64_t rc = raw_syscall2(SYS_SIGACTION, static_cast<uint64_t>(signum), handler);
        if (rc < 0) {
            return static_cast<int>(-rc);
        }
        saved_actions[signum] = *act;
    }
    return 0;
}

int sys_sigprocmask(int how, const sigset_t *__restrict set, sigset_t *__restrict retrieve) {
    uint64_t new_mask = 0;
    uint64_t old_mask = 0;
    if (set) {
        new_mask = static_cast<uint64_t>(set->sig[0]);
    }
    int64_t rc = raw_syscall3(SYS_SIGPROCMASK,
                              static_cast<uint64_t>(static_cast<int64_t>(how)),
                              set ? reinterpret_cast<uint64_t>(&new_mask) : 0ULL,
                              retrieve ? reinterpret_cast<uint64_t>(&old_mask) : 0ULL);
    if (rc < 0) return static_cast<int>(-rc);
    if (retrieve) {
        memset(retrieve, 0, sizeof(*retrieve));
        retrieve->sig[0] = static_cast<unsigned long>(old_mask);
    }
    return 0;
}

int sys_ftruncate(int fd, size_t size) {
    int64_t rc = raw_syscall2(SYS_FTRUNCATE, static_cast<uint64_t>(fd),
                              static_cast<uint64_t>(size));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_rename(const char *path, const char *new_path) {
    int64_t rc = raw_syscall2(SYS_RENAME, reinterpret_cast<uint64_t>(path),
                              reinterpret_cast<uint64_t>(new_path));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_renameat(int olddirfd, const char *old_path, int newdirfd, const char *new_path) {
    int64_t rc = raw_syscall4(SYS_RENAMEAT,
                              static_cast<uint64_t>(static_cast<int64_t>(olddirfd)),
                              reinterpret_cast<uint64_t>(old_path),
                              static_cast<uint64_t>(static_cast<int64_t>(newdirfd)),
                              reinterpret_cast<uint64_t>(new_path));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_readlinkat(int dirfd, const char *path, void *, size_t, ssize_t *) {
    if (!path) return EFAULT;
    eagleos_stat est;
    int64_t rc = raw_syscall4(SYS_FSTATAT,
                              static_cast<uint64_t>(static_cast<int64_t>(dirfd)),
                              reinterpret_cast<uint64_t>(path),
                              reinterpret_cast<uint64_t>(&est),
                              EAGLEOS_AT_SYMLINK_NOFOLLOW);
    if (rc < 0) return static_cast<int>(-rc);
    return EINVAL;
}

int sys_readlink(const char *path, void *buffer, size_t max_size, ssize_t *length) {
    return sys_readlinkat(AT_FDCWD, path, buffer, max_size, length);
}


int sys_socket(int family, int type, int protocol, int *fd) {
    int64_t rc = raw_syscall3(SYS_SOCKET,
                              static_cast<uint64_t>(static_cast<int64_t>(family)),
                              static_cast<uint64_t>(static_cast<int64_t>(type)),
                              static_cast<uint64_t>(static_cast<int64_t>(protocol)));
    if (rc < 0) return static_cast<int>(-rc);
    *fd = static_cast<int>(rc);
    return 0;
}

int sys_socketpair(int domain, int type_and_flags, int proto, int *fds) {
    int64_t rc = raw_syscall4(SYS_SOCKETPAIR,
                              static_cast<uint64_t>(static_cast<int64_t>(domain)),
                              static_cast<uint64_t>(static_cast<int64_t>(type_and_flags)),
                              static_cast<uint64_t>(static_cast<int64_t>(proto)),
                              reinterpret_cast<uint64_t>(fds));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_bind(int fd, const struct sockaddr *addr_ptr, socklen_t addr_length) {
    int64_t rc = raw_syscall3(SYS_BIND,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              reinterpret_cast<uint64_t>(addr_ptr),
                              static_cast<uint64_t>(addr_length));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_listen(int fd, int backlog) {
    int64_t rc = raw_syscall2(SYS_LISTEN,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              static_cast<uint64_t>(static_cast<int64_t>(backlog)));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_accept(int fd, int *newfd, struct sockaddr *addr_ptr, socklen_t *addr_length, int flags) {
    int64_t rc = raw_syscall4(SYS_ACCEPT,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              reinterpret_cast<uint64_t>(addr_ptr),
                              reinterpret_cast<uint64_t>(addr_length),
                              static_cast<uint64_t>(flags));
    if (rc < 0) return static_cast<int>(-rc);
    *newfd = static_cast<int>(rc);
    return 0;
}

int sys_connect(int fd, const struct sockaddr *addr_ptr, socklen_t addr_length) {
    int64_t rc = raw_syscall3(SYS_CONNECT,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              reinterpret_cast<uint64_t>(addr_ptr),
                              static_cast<uint64_t>(addr_length));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

int sys_shutdown(int sockfd, int how) {
    int64_t rc = raw_syscall2(SYS_SHUTDOWN,
                              static_cast<uint64_t>(static_cast<int64_t>(sockfd)),
                              static_cast<uint64_t>(static_cast<int64_t>(how)));
    return (rc < 0) ? static_cast<int>(-rc) : 0;
}

ssize_t sys_sendto(int fd, const void *buffer, size_t size, int flags,
                   const struct sockaddr *sock_addr, socklen_t addr_length, ssize_t *length) {
    int64_t rc = raw_syscall6(SYS_SENDTO,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              reinterpret_cast<uint64_t>(buffer),
                              static_cast<uint64_t>(size),
                              static_cast<uint64_t>(static_cast<uint32_t>(flags)),
                              reinterpret_cast<uint64_t>(sock_addr),
                              static_cast<uint64_t>(addr_length));
    if (rc < 0) return static_cast<ssize_t>(-rc);
    if (length) *length = static_cast<ssize_t>(rc);
    return 0;
}

ssize_t sys_recvfrom(int fd, void *buffer, size_t size, int flags,
                     struct sockaddr *sock_addr, socklen_t *addr_length, ssize_t *length) {
    uint32_t alen = (sock_addr && addr_length) ? static_cast<uint32_t>(*addr_length) : 0U;
    int64_t rc = raw_syscall6(SYS_RECVFROM,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              reinterpret_cast<uint64_t>(buffer),
                              static_cast<uint64_t>(size),
                              static_cast<uint64_t>(static_cast<uint32_t>(flags)),
                              reinterpret_cast<uint64_t>(sock_addr),
                              reinterpret_cast<uint64_t>((sock_addr && addr_length) ? &alen : nullptr));
    if (rc < 0) return static_cast<ssize_t>(-rc);
    if (sock_addr && addr_length) *addr_length = static_cast<socklen_t>(alen);
    if (length) *length = static_cast<ssize_t>(rc);
    return 0;
}

int sys_msg_send(int fd, const struct msghdr *hdr, int flags, ssize_t *length) {
    if (!hdr) return EINVAL;
    if (hdr->msg_iovlen == 0) {
        return static_cast<int>(sys_sendto(fd, nullptr, 0, flags,
            static_cast<const struct sockaddr *>(hdr->msg_name), hdr->msg_namelen, length));
    }
    if (hdr->msg_iovlen == 1) {
        return static_cast<int>(sys_sendto(fd, hdr->msg_iov[0].iov_base, hdr->msg_iov[0].iov_len, flags,
            static_cast<const struct sockaddr *>(hdr->msg_name), hdr->msg_namelen, length));
    }
    uint8_t tmp[4096];
    size_t total = 0;
    for (size_t i = 0; i < static_cast<size_t>(hdr->msg_iovlen); i++) {
        if (total + hdr->msg_iov[i].iov_len > sizeof(tmp)) return EMSGSIZE;
        memcpy(tmp + total, hdr->msg_iov[i].iov_base, hdr->msg_iov[i].iov_len);
        total += hdr->msg_iov[i].iov_len;
    }
    return static_cast<int>(sys_sendto(fd, tmp, total, flags,
        static_cast<const struct sockaddr *>(hdr->msg_name), hdr->msg_namelen, length));
}

int sys_msg_recv(int fd, struct msghdr *hdr, int flags, ssize_t *length) {
    if (!hdr) return EINVAL;
    socklen_t alen = hdr->msg_namelen;
    if (hdr->msg_iovlen == 1) {
        int err = static_cast<int>(sys_recvfrom(fd, hdr->msg_iov[0].iov_base, hdr->msg_iov[0].iov_len, flags,
            static_cast<struct sockaddr *>(hdr->msg_name), hdr->msg_name ? &alen : nullptr, length));
        if (err == 0 && hdr->msg_name) hdr->msg_namelen = alen;
        return err;
    }
    uint8_t tmp[4096];
    size_t cap = 0;
    for (size_t i = 0; i < static_cast<size_t>(hdr->msg_iovlen); i++) cap += hdr->msg_iov[i].iov_len;
    if (cap > sizeof(tmp)) cap = sizeof(tmp);
    ssize_t got = 0;
    int err = static_cast<int>(sys_recvfrom(fd, tmp, cap, flags,
        static_cast<struct sockaddr *>(hdr->msg_name), hdr->msg_name ? &alen : nullptr, &got));
    if (err != 0) return err;
    if (hdr->msg_name) hdr->msg_namelen = alen;
    size_t off = 0;
    for (size_t i = 0; i < static_cast<size_t>(hdr->msg_iovlen) && off < static_cast<size_t>(got); i++) {
        size_t chunk = hdr->msg_iov[i].iov_len;
        if (chunk > static_cast<size_t>(got) - off) chunk = static_cast<size_t>(got) - off;
        memcpy(hdr->msg_iov[i].iov_base, tmp + off, chunk);
        off += chunk;
    }
    if (length) *length = got;
    return 0;
}

int sys_sockname(int fd, struct sockaddr *addr_ptr, socklen_t max_addr_length, socklen_t *actual_length) {
    uint32_t alen = static_cast<uint32_t>(max_addr_length);
    int64_t rc = raw_syscall3(SYS_GETSOCKNAME,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              reinterpret_cast<uint64_t>(addr_ptr),
                              reinterpret_cast<uint64_t>(&alen));
    if (rc < 0) return static_cast<int>(-rc);
    if (actual_length) *actual_length = static_cast<socklen_t>(alen);
    return 0;
}

int sys_peername(int fd, struct sockaddr *addr_ptr, socklen_t max_addr_length, socklen_t *actual_length) {
    uint32_t alen = static_cast<uint32_t>(max_addr_length);
    int64_t rc = raw_syscall3(SYS_GETPEERNAME,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              reinterpret_cast<uint64_t>(addr_ptr),
                              reinterpret_cast<uint64_t>(&alen));
    if (rc < 0) return static_cast<int>(-rc);
    if (actual_length) *actual_length = static_cast<socklen_t>(alen);
    return 0;
}

int sys_setsockopt(int fd, int layer, int number, const void *buffer, socklen_t size) {
    int64_t rc = raw_syscall6(SYS_SETSOCKOPT,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              static_cast<uint64_t>(static_cast<int64_t>(layer)),
                              static_cast<uint64_t>(static_cast<int64_t>(number)),
                              reinterpret_cast<uint64_t>(buffer),
                              static_cast<uint64_t>(size),
                              0ULL);
    if (rc < 0) {
        errno = static_cast<int>(-rc);
        return -1;
    }
    return 0;
}

int sys_getsockopt(int fd, int layer, int number, void *__restrict buffer, socklen_t *__restrict size) {
    uint32_t ulen = size ? static_cast<uint32_t>(*size) : 0U;
    int64_t rc = raw_syscall6(SYS_GETSOCKOPT,
                              static_cast<uint64_t>(static_cast<int64_t>(fd)),
                              static_cast<uint64_t>(static_cast<int64_t>(layer)),
                              static_cast<uint64_t>(static_cast<int64_t>(number)),
                              reinterpret_cast<uint64_t>(buffer),
                              reinterpret_cast<uint64_t>(&ulen),
                              0ULL);
    if (rc < 0) {
        errno = static_cast<int>(-rc);
        return -1;
    }
    if (size) *size = static_cast<socklen_t>(ulen);
    return 0;
}

int sys_poll(struct pollfd *fds, nfds_t count, int timeout, int *num_events) {
    int64_t rc = raw_syscall3(SYS_POLL, reinterpret_cast<uint64_t>(fds),
                              static_cast<uint64_t>(count),
                              static_cast<uint64_t>(static_cast<int64_t>(timeout)));
    if (rc < 0) return static_cast<int>(-rc);
    if (num_events) *num_events = static_cast<int>(rc);
    return 0;
}

#endif // !MLIBC_BUILDING_RTLD

} // namespace mlibc
