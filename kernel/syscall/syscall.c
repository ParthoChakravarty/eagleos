#include <eagleos/syscall.h>
#include <eagleos/console.h>
#include <eagleos/elf.h>
#include <eagleos/errno.h>
#include <eagleos/gdt.h>
#include <eagleos/heap.h>
#include <eagleos/sched.h>
#include <eagleos/shell.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IA32_EFER_MSR           0xC0000080U
#define IA32_STAR_MSR           0xC0000081U
#define IA32_LSTAR_MSR          0xC0000082U
#define IA32_FMASK_MSR          0xC0000084U
#define IA32_GS_BASE_MSR        0xC0000101U
#define IA32_KERNEL_GS_BASE_MSR 0xC0000102U
#define IA32_EFER_SCE           (1ULL << 0)
#define SYSCALL_FMASK_VALUE     ((1ULL << 8) | (1ULL << 9) | (1ULL << 10) | (1ULL << 18))
#define SYSCALL_IO_CHUNK        4096U

struct cpu_local {
    uint64_t kernel_rsp;
    uint64_t user_rsp;
} __attribute__((aligned(16)));

static struct cpu_local bsp_cpu_local;
extern void syscall_entry(void);

static inline uint64_t read_msr(uint32_t msr)
{
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static inline void write_msr(uint32_t msr, uint64_t value)
{
    uint32_t low = (uint32_t)(value & 0xFFFFFFFFU);
    uint32_t high = (uint32_t)(value >> 32);
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"(low), "d"(high) : "memory");
}

void syscall_init(void)
{
    bsp_cpu_local.kernel_rsp = 0;
    bsp_cpu_local.user_rsp = 0;
    write_msr(IA32_GS_BASE_MSR, (uint64_t)(uintptr_t)&bsp_cpu_local);
    write_msr(IA32_KERNEL_GS_BASE_MSR, 0ULL);

    uint64_t efer = read_msr(IA32_EFER_MSR);
    write_msr(IA32_EFER_MSR, efer | IA32_EFER_SCE);

    uint64_t star = ((uint64_t)GDT_KERNEL_DATA_SELECTOR << 48) |
                    ((uint64_t)GDT_KERNEL_CODE_SELECTOR << 32);
    write_msr(IA32_STAR_MSR, star);
    write_msr(IA32_LSTAR_MSR, (uint64_t)(uintptr_t)syscall_entry);
    write_msr(IA32_FMASK_MSR, SYSCALL_FMASK_VALUE);
}

void syscall_set_kernel_stack(uint64_t kernel_rsp)
{
    bsp_cpu_local.kernel_rsp = kernel_rsp;
}

static int copy_from_user(void *dst, uint64_t user_src, size_t len)
{
    if (len == 0) { return 0; }
    if (!vmm_check_user_range(sched_current_address_space(), user_src, len, false)) {
        return -EFAULT;
    }
    memcpy(dst, (const void *)(uintptr_t)user_src, len);
    return 0;
}

static int copy_to_user(uint64_t user_dst, const void *src, size_t len)
{
    if (len == 0) { return 0; }
    if (!vmm_check_user_range(sched_current_address_space(), user_dst, len, true)) {
        return -EFAULT;
    }
    memcpy((void *)(uintptr_t)user_dst, src, len);
    return 0;
}

static int copy_user_string(char *dst, size_t max_len, uint64_t user_str)
{
    if (dst == NULL || max_len == 0 || user_str == 0) { return -EFAULT; }
    struct vmm_address_space *space = sched_current_address_space();
    for (size_t i = 0; i < max_len; i++) {
        uint64_t addr = user_str + (uint64_t)i;
        if (i == 0 || (addr & (VMM_PAGE_SIZE - 1ULL)) == 0) {
            if (!vmm_check_user_range(space, addr, 1U, false)) {
                return -EFAULT;
            }
        }
        char c = *(const char *)(uintptr_t)addr;
        dst[i] = c;
        if (c == '\0') { return 0; }
    }
    dst[max_len - 1U] = '\0';
    return -ENAMETOOLONG;
}

static int64_t sys_read(int fd, uint64_t user_buf, size_t count)
{
    if (count == 0) { return 0; }
    if (count > SYSCALL_IO_CHUNK) { count = SYSCALL_IO_CHUNK; }
    if (!vmm_check_user_range(sched_current_address_space(), user_buf, count, true)) {
        return -EFAULT;
    }
    uint8_t *kbuf = (uint8_t *)kmalloc(count);
    if (kbuf == NULL) { return -ENOMEM; }
    int64_t n = vfs_read(sched_current_fd_table(), fd, kbuf, count);
    if (n > 0) {
        int rc = copy_to_user(user_buf, kbuf, (size_t)n);
        if (rc < 0) { kfree(kbuf); return rc; }
    }
    kfree(kbuf);
    return n;
}

static int64_t sys_write(int fd, uint64_t user_buf, size_t count)
{
    if (count == 0) { return 0; }
    if (count > SYSCALL_IO_CHUNK) { count = SYSCALL_IO_CHUNK; }
    uint8_t *kbuf = (uint8_t *)kmalloc(count);
    if (kbuf == NULL) { return -ENOMEM; }
    int rc = copy_from_user(kbuf, user_buf, count);
    if (rc < 0) { kfree(kbuf); return rc; }
    int64_t n = vfs_write(sched_current_fd_table(), fd, kbuf, count);
    kfree(kbuf);
    return n;
}

static int64_t sys_open(uint64_t user_path, uint32_t flags, uint32_t mode)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    return (rc < 0) ? rc : vfs_open(sched_current_fd_table(), sched_current_cwd(), path, flags, mode);
}

static int64_t sys_stat(uint64_t user_path, uint64_t user_out)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }
    struct vfs_stat vst;
    rc = vfs_stat(sched_current_cwd(), path, &vst);
    if (rc < 0) { return rc; }
    struct eagleos_stat est;
    memset(&est, 0, sizeof(est));
    est.st_ino = vst.st_ino;
    est.st_mode = vst.st_mode;
    est.st_type = (uint32_t)vst.st_type;
    est.st_size = vst.st_size;
    est.st_nlink = vst.st_nlink;
    rc = copy_to_user(user_out, &est, sizeof(est));
    return (rc < 0) ? rc : 0;
}

static int64_t sys_readdir(uint64_t user_path, size_t index, uint64_t user_out)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }
    struct vfs_dirent vde;
    rc = vfs_readdir(sched_current_cwd(), path, index, &vde);
    if (rc < 0) { return rc; }
    struct eagleos_dirent ede;
    memset(&ede, 0, sizeof(ede));
    ede.ino = vde.ino;
    ede.type = (uint32_t)vde.type;
    ede.mode = vde.mode;
    ede.size = vde.size;
    strlcpy(ede.name, vde.name, sizeof(ede.name));
    rc = copy_to_user(user_out, &ede, sizeof(ede));
    return (rc < 0) ? rc : 0;
}

static int64_t sys_getcwd(uint64_t user_buf, size_t size)
{
    const char *cwd = sched_current_cwd();
    size_t needed = strlen(cwd) + 1U;
    if (size < needed) { return -ERANGE; }
    int rc = copy_to_user(user_buf, cwd, needed);
    return (rc < 0) ? rc : (int64_t)(needed - 1U);
}

static int64_t sys_spawn(uint64_t user_path, uint64_t user_argv)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }

    char *kargs[ELF_MAX_ARGS];
    const char *kargv[ELF_MAX_ARGS];
    size_t argc = 0;

    if (user_argv != 0) {
        for (size_t i = 0; i < ELF_MAX_ARGS; i++) {
            uint64_t ptr = 0;
            rc = copy_from_user(&ptr, user_argv + (uint64_t)i * sizeof(uint64_t), sizeof(ptr));
            if (rc < 0) { goto cleanup; }
            if (ptr == 0) { break; }
            char *buf = (char *)kmalloc(VFS_PATH_MAX);
            if (buf == NULL) { rc = -ENOMEM; goto cleanup; }
            rc = copy_user_string(buf, VFS_PATH_MAX, ptr);
            if (rc < 0) { kfree(buf); goto cleanup; }
            kargs[argc] = buf;
            kargv[argc] = buf;
            argc++;
        }
    }

    rc = process_spawn(sched_current_cwd(), path, argc > 0 ? kargv : NULL, argc);

cleanup:
    for (size_t i = 0; i < argc; i++) {
        kfree(kargs[i]);
    }
    return rc;
}

static int64_t sys_waitpid(int pid, uint64_t user_status_ptr)
{
    int status = 0;
    int rc = process_waitpid(pid, &status);
    if (rc < 0) { return rc; }
    if (user_status_ptr != 0) {
        int copy_rc = copy_to_user(user_status_ptr, &status, sizeof(status));
        if (copy_rc < 0) { return copy_rc; }
    }
    return rc;
}

int64_t syscall_dispatch(struct syscall_frame *frame)
{
    uint64_t num = frame->rax;
    uint64_t a1 = frame->rdi, a2 = frame->rsi, a3 = frame->rdx;

    switch (num) {
        case SYS_EXIT:      sched_exit_current((int)a1);
        case SYS_READ:      return sys_read((int)a1, a2, (size_t)a3);
        case SYS_WRITE:     return sys_write((int)a1, a2, (size_t)a3);
        case SYS_OPEN:      return sys_open(a1, (uint32_t)a2, (uint32_t)a3);
        case SYS_CLOSE:     return vfs_close(sched_current_fd_table(), (int)a1);
        case SYS_LSEEK:     return vfs_lseek(sched_current_fd_table(), (int)a1, (int64_t)a2, (int)a3);
        case SYS_STAT:      return sys_stat(a1, a2);
        case SYS_READDIR:   return sys_readdir(a1, (size_t)a2, a3);
        case SYS_MKDIR: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            return (rc < 0) ? rc : vfs_mkdir(sched_current_cwd(), path, (uint32_t)a2);
        }
        case SYS_UNLINK: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            return (rc < 0) ? rc : vfs_unlink(sched_current_cwd(), path);
        }
        case SYS_RMDIR: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            return (rc < 0) ? rc : vfs_rmdir(sched_current_cwd(), path);
        }
        case SYS_GETCWD:    return sys_getcwd(a1, (size_t)a2);
        case SYS_CHDIR: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            return (rc < 0) ? rc : sched_set_current_cwd(path);
        }
        case SYS_GETPID:    return (int64_t)sched_current_tid();
        case SYS_SLEEP_MS:  sched_sleep_ms(a1 > 60000ULL ? 60000ULL : a1); return 0;
        case SYS_SPAWN:     return sys_spawn(a1, a2);
        case SYS_WAITPID:   return sys_waitpid((int)a1, a2);
        case SYS_UPTIME_MS: return (int64_t)(timer_get_ticks() * (1000ULL / TIMER_HZ));
        case SYS_DUP:       return vfs_dup(sched_current_fd_table(), (int)a1);
        case SYS_DUP2:      return vfs_dup2(sched_current_fd_table(), (int)a1, (int)a2);
        case SYS_SYSCTL:    return kernel_sysctl((uint32_t)a1);
        default:            return -ENOSYS;
    }
}
