#include <eagleos/syscall.h>
#include <eagleos/console.h>
#include <eagleos/devfs.h>
#include <eagleos/framebuffer.h>
#include <eagleos/hda.h>
#include <eagleos/pty.h>
#include <eagleos/random.h>
#include <eagleos/i2c_hid.h>
#include <eagleos/elf.h>
#include <eagleos/errno.h>
#include <eagleos/gdt.h>
#include <eagleos/heap.h>
#include <eagleos/pipe.h>
#include <eagleos/net.h>
#include <eagleos/unix_sock.h>
#include <eagleos/rtc.h>
#include <eagleos/sched.h>
#include <eagleos/shell.h>
#include <eagleos/smp.h>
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

void syscall_init_cpu(void)
{
    write_msr(IA32_EFER_MSR, read_msr(IA32_EFER_MSR) | IA32_EFER_SCE);

    uint64_t star = ((uint64_t)GDT_KERNEL_DATA_SELECTOR << 48) |
                    ((uint64_t)GDT_KERNEL_CODE_SELECTOR << 32);
    write_msr(IA32_STAR_MSR, star);
    write_msr(IA32_LSTAR_MSR, (uint64_t)(uintptr_t)syscall_entry);
    write_msr(IA32_FMASK_MSR, SYSCALL_FMASK_VALUE);
}

void syscall_init(void)
{
    smp_current_cpu()->kernel_rsp = 0ULL;
    smp_current_cpu()->user_rsp = 0ULL;
    syscall_init_cpu();
}

void syscall_set_kernel_stack(uint64_t kernel_rsp)
{
    smp_current_cpu()->kernel_rsp = kernel_rsp;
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
            if (!vmm_check_user_range(space, addr, 1U, false)) { return -EFAULT; }
        }
        char c = *(const char *)(uintptr_t)addr;
        dst[i] = c;
        if (c == '\0') { return 0; }
    }
    dst[max_len - 1U] = '\0';
    return -ENAMETOOLONG;
}

static int copy_user_argv(uint64_t user_argv, char *kargs[ELF_MAX_ARGS],
                          const char *kargv[ELF_MAX_ARGS], size_t *argc_out)
{
    size_t argc = 0;
    if (user_argv != 0) {
        for (size_t i = 0; i < ELF_MAX_ARGS; i++) {
            uint64_t ptr = 0;
            int rc = copy_from_user(&ptr, user_argv + (uint64_t)i * sizeof(uint64_t), sizeof(ptr));
            if (rc < 0) { goto fail; }
            if (ptr == 0) { break; }

            char *buf = (char *)kmalloc(VFS_PATH_MAX);
            if (buf == NULL) { rc = -ENOMEM; goto fail; }
            rc = copy_user_string(buf, VFS_PATH_MAX, ptr);
            if (rc < 0) { kfree(buf); goto fail; }
            kargs[argc] = buf;
            kargv[argc] = buf;
            argc++;
        }
    }
    *argc_out = argc;
    return 0;

fail:
    for (size_t i = 0; i < argc; i++) { kfree(kargs[i]); }
    *argc_out = 0;
    return -EFAULT;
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
    if (rc < 0) { return rc; }
    return vfs_open(sched_current_fd_table(), sched_current_cwd(), path, flags, mode);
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
    est.st_mtime_sec = vst.st_mtime;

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

#define EXEC_POOL_SIZE 16384U
#define EXEC_STR_MAX   512U

static int copy_user_strvec_into_pool(
    uint64_t user_vec,
    const char **out_ptrs,
    size_t max_items,
    size_t *count_out,
    char *pool,
    size_t pool_cap,
    size_t *pool_used
)
{
    size_t count = 0;
    if (user_vec != 0) {
        char tmp[EXEC_STR_MAX];
        for (size_t i = 0; i < max_items; i++) {
            uint64_t ptr = 0;
            int rc = copy_from_user(&ptr, user_vec + (uint64_t)i * sizeof(uint64_t), sizeof(ptr));
            if (rc < 0) { return rc; }
            if (ptr == 0) { break; }

            rc = copy_user_string(tmp, sizeof(tmp), ptr);
            if (rc < 0) { return rc; }

            size_t len = strlen(tmp) + 1U;
            if (*pool_used + len > pool_cap) { return -E2BIG; }

            char *dst = pool + *pool_used;
            memcpy(dst, tmp, len);
            *pool_used += len;
            out_ptrs[count++] = dst;
        }
        if (count == max_items) {
            uint64_t extra = 0;
            int rc = copy_from_user(&extra, user_vec + (uint64_t)max_items * sizeof(uint64_t), sizeof(extra));
            if (rc < 0) { return rc; }
            if (extra != 0) { return -E2BIG; }
        }
    }
    *count_out = count;
    return 0;
}

static int64_t sys_spawn(uint64_t user_path, uint64_t user_argv)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }

    char *kargs[ELF_MAX_ARGS];
    const char *kargv[ELF_MAX_ARGS];
    size_t argc = 0;
    rc = copy_user_argv(user_argv, kargs, kargv, &argc);
    if (rc < 0) { return rc; }

    rc = process_spawn(sched_current_cwd(), path, argc > 0 ? kargv : NULL, argc, NULL, 0U);
    for (size_t i = 0; i < argc; i++) { kfree(kargs[i]); }
    return rc;
}

static int64_t sys_execve(uint64_t user_path, uint64_t user_argv, uint64_t user_envp)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }

    char *exec_pool = (char *)kmalloc(EXEC_POOL_SIZE);
    if (exec_pool == NULL) { return -ENOMEM; }

    const char *kargv[ELF_MAX_ARGS];
    const char *kenvp[ELF_MAX_ENVS];
    size_t argc = 0;
    size_t envc = 0;
    size_t pool_used = 0;

    rc = copy_user_strvec_into_pool(user_argv, kargv, ELF_MAX_ARGS, &argc,
                                    exec_pool, EXEC_POOL_SIZE, &pool_used);
    if (rc < 0) { kfree(exec_pool); return rc; }

    rc = copy_user_strvec_into_pool(user_envp, kenvp, ELF_MAX_ENVS, &envc,
                                    exec_pool, EXEC_POOL_SIZE, &pool_used);
    if (rc < 0) { kfree(exec_pool); return rc; }

    rc = process_execve(path,
                        argc > 0 ? kargv : NULL, argc,
                        envc > 0 ? kenvp : NULL, envc,
                        exec_pool);
    kfree(exec_pool);
    return rc;
}

static int64_t sys_waitpid(int pid, uint64_t user_status_ptr, uint32_t wait_flags)
{
    int status = 0;
    int rc = process_waitpid(pid, &status, wait_flags);
    if (rc <= 0) { return rc; }
    if (user_status_ptr != 0) {
        int copy_rc = copy_to_user(user_status_ptr, &status, sizeof(status));
        if (copy_rc < 0) { return copy_rc; }
    }
    return rc;
}

static int64_t sys_pipe(uint64_t user_fds_ptr)
{
    int fds[2] = { -1, -1 };
    int rc = pipe_create(sched_current_fd_table(), fds);
    if (rc < 0) { return rc; }

    int copy_rc = copy_to_user(user_fds_ptr, fds, sizeof(fds));
    if (copy_rc < 0) {
        (void)vfs_close(sched_current_fd_table(), fds[0]);
        (void)vfs_close(sched_current_fd_table(), fds[1]);
        return copy_rc;
    }
    return 0;
}


static int sys_isatty_fd(int fd)
{
    struct vfs_file *f = vfs_fd_get_file(sched_current_fd_table(), fd);
    if (f == NULL) { return -EBADF; }
    bool ok = (f->node == console_get_vnode()) || pty_is_node(f->node);
    vfs_file_put(f);
    return ok ? 0 : -ENOTTY;
}

static int64_t sys_ioctl(int fd, uint32_t req, uint64_t user_arg)
{
    struct vfs_fd_table *table = sched_current_fd_table();
    if (table == NULL || fd < 0 || (size_t)fd >= VFS_MAX_FDS) { return -EBADF; }

    struct vfs_file *f = table->entries[fd];
    if (f == NULL) { return -EBADF; }
    if (f->node == NULL || f->node->type != VFS_TYPE_CHARDEV) { return -ENOTTY; }

    /* /dev/fb0 framebuffer ioctls */
    if (devfs_is_fb_node(f->node)) {
        switch (req) {
            case EAGLEOS_FBIOGET_INFO: {
                struct eagleos_fb_info info;
                if (!framebuffer_get_info(&info)) { return -ENODEV; }
                return copy_to_user(user_arg, &info, sizeof(info));
            }
            case EAGLEOS_FBIOSET_MODE: {
                uint32_t mode = 0U;
                int rc = copy_from_user(&mode, user_arg, sizeof(mode));
                if (rc < 0) { return rc; }
                console_set_graphics_mode(mode != 0U, sched_current_pid());
                return 0;
            }
            default:
                return -ENOTTY;
        }
    }

    /* /dev/input/mouse0 touchpad runtime configuration ioctls */
    if (devfs_is_mouse_node(f->node)) {
        switch (req) {
            case EAGLEOS_TP_GET_CFG: {
                struct eagleos_touchpad_cfg cfg;
                touchpad_get_config(&cfg);
                return copy_to_user(user_arg, &cfg, sizeof(cfg));
            }
            case EAGLEOS_TP_SET_CFG: {
                struct eagleos_touchpad_cfg cfg;
                int rc = copy_from_user(&cfg, user_arg, sizeof(cfg));
                if (rc < 0) { return rc; }
                touchpad_set_config(&cfg);
                return 0;
            }
            default:
                return -ENOTTY;
        }
    }

    /* /dev/audio Intel HDA ioctls */
    if (devfs_is_audio_node(f->node)) {
        switch (req) {
            case EAGLEOS_AUDIO_GET_INFO: {
                struct eagleos_audio_info info;
                (void)hda_get_info(&info);
                return copy_to_user(user_arg, &info, sizeof(info));
            }
            case EAGLEOS_AUDIO_SET_VOL: {
                struct eagleos_audio_vol vol;
                int rc = copy_from_user(&vol, user_arg, sizeof(vol));
                if (rc < 0) { return rc; }
                return hda_set_volume(&vol);
            }
            case EAGLEOS_AUDIO_DRAIN:
                return hda_drain();
            case EAGLEOS_AUDIO_FLUSH:
                hda_flush();
                return 0;
            default:
                return -ENOTTY;
        }
    }

    /* Unix98 PTY master/slave ioctls */
    if (pty_is_node(f->node)) {
        return pty_handle_ioctl(f->node, req, user_arg, copy_from_user, copy_to_user);
    }

    /* Console TTY ioctls */
    if (f->node != console_get_vnode()) { return -ENOTTY; }

    switch (req) {
        case EAGLEOS_TCGETS: {
            struct eagleos_termios t;
            int rc = console_ioctl(req, &t);
            if (rc < 0) { return rc; }
            return copy_to_user(user_arg, &t, sizeof(t));
        }
        case EAGLEOS_TCSETS:
        case EAGLEOS_TCSETSW:
        case EAGLEOS_TCSETSF: {
            struct eagleos_termios t;
            int rc = copy_from_user(&t, user_arg, sizeof(t));
            if (rc < 0) { return rc; }
            return console_ioctl(req, &t);
        }
        case EAGLEOS_TIOCGPGRP: {
            int pgrp = 0;
            int rc = console_ioctl(req, &pgrp);
            if (rc < 0) { return rc; }
            return copy_to_user(user_arg, &pgrp, sizeof(pgrp));
        }
        case EAGLEOS_TIOCSPGRP: {
            int pgrp = 0;
            int rc = copy_from_user(&pgrp, user_arg, sizeof(pgrp));
            if (rc < 0) { return rc; }
            return console_ioctl(req, &pgrp);
        }
        case EAGLEOS_TIOCGWINSZ: {
            struct eagleos_winsize ws;
            int rc = console_ioctl(req, &ws);
            if (rc < 0) { return rc; }
            return copy_to_user(user_arg, &ws, sizeof(ws));
        }
        default:
            return -ENOTTY;
    }
}

static int64_t sys_fstat(int fd, uint64_t user_out)
{
    struct vfs_stat vst;
    int rc = vfs_fstat(sched_current_fd_table(), fd, &vst);
    if (rc < 0) { return rc; }

    struct eagleos_stat est;
    memset(&est, 0, sizeof(est));
    est.st_ino = vst.st_ino;
    est.st_mode = vst.st_mode;
    est.st_type = (uint32_t)vst.st_type;
    est.st_size = vst.st_size;
    est.st_nlink = vst.st_nlink;
    est.st_mtime_sec = vst.st_mtime;

    rc = copy_to_user(user_out, &est, sizeof(est));
    return (rc < 0) ? rc : 0;
}

static int64_t sys_clock_gettime(int clock_id, uint64_t user_ts)
{
    struct eagleos_timespec ts;
    memset(&ts, 0, sizeof(ts));

    if (clock_id == EAGLEOS_CLOCK_REALTIME) {
        rtc_get_realtime(&ts.tv_sec, &ts.tv_nsec);
    } else if (clock_id == EAGLEOS_CLOCK_MONOTONIC) {
        rtc_get_monotonic(&ts.tv_sec, &ts.tv_nsec);
    } else {
        return -EINVAL;
    }

    int rc = copy_to_user(user_ts, &ts, sizeof(ts));
    return (rc < 0) ? rc : 0;
}

static int64_t sys_clock_settime(int clock_id, uint64_t user_ts)
{
    if (clock_id != EAGLEOS_CLOCK_REALTIME) { return -EINVAL; }
    struct eagleos_timespec ts;
    int rc = copy_from_user(&ts, user_ts, sizeof(ts));
    if (rc < 0) { return rc; }
    return rtc_set_realtime(ts.tv_sec, ts.tv_nsec) ? 0 : -EINVAL;
}

static int64_t sys_getrandom(uint64_t user_buf, size_t len, uint32_t flags)
{
    (void)flags;
    if (len == 0U) { return 0; }
    if (user_buf == 0ULL) { return -EFAULT; }
    size_t max_len = (len > 4096U) ? 4096U : len;
    uint8_t kbuf[256];
    size_t done = 0U;
    while (done < max_len) {
        size_t chunk = max_len - done;
        if (chunk > sizeof(kbuf)) { chunk = sizeof(kbuf); }
        random_bytes(kbuf, chunk);
        int rc = copy_to_user(user_buf + done, kbuf, chunk);
        if (rc < 0) { return (done > 0U) ? (int64_t)done : rc; }
        done += chunk;
    }
    return (int64_t)done;
}

static int64_t sys_getdents(int fd, uint64_t user_buf, size_t max_entries)
{
    if (max_entries == 0U) { return 0; }
    if (max_entries > 16U) { max_entries = 16U; }

    struct vfs_dirent *kents = (struct vfs_dirent *)kcalloc(max_entries, sizeof(struct vfs_dirent));
    if (kents == NULL) { return -ENOMEM; }

    int count = vfs_getdents(sched_current_fd_table(), fd, kents, max_entries);
    if (count <= 0) {
        kfree(kents);
        return count;
    }

    for (int i = 0; i < count; i++) {
        struct eagleos_dirent ede;
        memset(&ede, 0, sizeof(ede));
        ede.ino = kents[i].ino;
        ede.type = (uint32_t)kents[i].type;
        ede.mode = kents[i].mode;
        ede.size = kents[i].size;
        strlcpy(ede.name, kents[i].name, sizeof(ede.name));

        int rc = copy_to_user(user_buf + (uint64_t)i * sizeof(ede), &ede, sizeof(ede));
        if (rc < 0) {
            kfree(kents);
            return rc;
        }
    }

    kfree(kents);
    return count;
}

static int64_t sys_uname(uint64_t user_out)
{
    struct eagleos_utsname u;
    memset(&u, 0, sizeof(u));
    strlcpy(u.sysname, "EagleOS", sizeof(u.sysname));
    strlcpy(u.nodename, "eagleos", sizeof(u.nodename));
    strlcpy(u.release, "0.22.0", sizeof(u.release));
    strlcpy(u.version, "EagleOS v0.22.0 x86_64", sizeof(u.version));
    strlcpy(u.machine, "x86_64", sizeof(u.machine));

    struct vfs_fd_table *kfds = vfs_kernel_fd_table();
    if (kfds != NULL) {
        int hfd = vfs_open(kfds, "/", "/etc/hostname", VFS_O_RDONLY, 0);
        if (hfd >= 0) {
            char hbuf[64];
            int64_t n = vfs_read(kfds, hfd, hbuf, sizeof(hbuf) - 1U);
            (void)vfs_close(kfds, hfd);
            if (n > 0) {
                hbuf[n] = '\0';
                for (int64_t i = 0; i < n; i++) {
                    if (hbuf[i] == '\n' || hbuf[i] == '\r') { hbuf[i] = '\0'; break; }
                }
                if (hbuf[0] != '\0') {
                    strlcpy(u.nodename, hbuf, sizeof(u.nodename));
                }
            }
        }
    }

    int rc = copy_to_user(user_out, &u, sizeof(u));
    return (rc < 0) ? rc : 0;
}

static int64_t sys_access(uint64_t user_path, int mode)
{
    (void)mode;
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }

    struct vfs_stat st;
    return vfs_stat(sched_current_cwd(), path, &st);
}


static int64_t sys_openat(int dirfd, uint64_t user_path, uint32_t flags, uint32_t mode)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }
    return vfs_openat(sched_current_fd_table(), sched_current_cwd(), dirfd, path, flags, mode);
}

static int64_t sys_fstatat(int dirfd, uint64_t user_path, uint64_t user_out, uint32_t flags)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }

    struct vfs_stat vst;
    rc = vfs_fstatat(sched_current_fd_table(), sched_current_cwd(), dirfd, path, &vst, flags);
    if (rc < 0) { return rc; }

    struct eagleos_stat est;
    memset(&est, 0, sizeof(est));
    est.st_ino = vst.st_ino;
    est.st_mode = vst.st_mode;
    est.st_type = (uint32_t)vst.st_type;
    est.st_size = vst.st_size;
    est.st_nlink = vst.st_nlink;
    est.st_mtime_sec = vst.st_mtime;

    rc = copy_to_user(user_out, &est, sizeof(est));
    return (rc < 0) ? rc : 0;
}

static int64_t sys_mkdirat(int dirfd, uint64_t user_path, uint32_t mode)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }
    return vfs_mkdirat(sched_current_fd_table(), sched_current_cwd(), dirfd, path, mode);
}

static int64_t sys_unlinkat(int dirfd, uint64_t user_path, uint32_t flags)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }
    return vfs_unlinkat(sched_current_fd_table(), sched_current_cwd(), dirfd, path, flags);
}

static int64_t sys_faccessat(int dirfd, uint64_t user_path, int mode, uint32_t flags)
{
    char path[VFS_PATH_MAX];
    int rc = copy_user_string(path, sizeof(path), user_path);
    if (rc < 0) { return rc; }
    return vfs_faccessat(sched_current_fd_table(), sched_current_cwd(), dirfd, path, mode, flags);
}

static int64_t sys_renameat(int olddirfd, uint64_t user_oldpath, int newdirfd, uint64_t user_newpath)
{
    char oldp[VFS_PATH_MAX];
    char newp[VFS_PATH_MAX];
    int rc = copy_user_string(oldp, sizeof(oldp), user_oldpath);
    if (rc < 0) { return rc; }
    rc = copy_user_string(newp, sizeof(newp), user_newpath);
    if (rc < 0) { return rc; }
    return vfs_renameat(sched_current_fd_table(), sched_current_cwd(), olddirfd, oldp, newdirfd, newp);
}

static int64_t sys_sigprocmask(int how, uint64_t user_set, uint64_t user_oldset)
{
    uint64_t new_mask = 0;
    uint64_t old_mask = 0;
    if (user_set != 0) {
        int rc = copy_from_user(&new_mask, user_set, sizeof(new_mask));
        if (rc < 0) { return rc; }
    }
    int rc = sched_sigprocmask(how, (user_set != 0) ? &new_mask : NULL,
                               (user_oldset != 0) ? &old_mask : NULL);
    if (rc < 0) { return rc; }
    if (user_oldset != 0) {
        rc = copy_to_user(user_oldset, &old_mask, sizeof(old_mask));
        if (rc < 0) { return rc; }
    }
    return 0;
}


static int64_t sys_futex_wait(uint64_t user_addr, int expected, uint64_t user_timeout_ts)
{
    uint64_t timeout_ms = 0;
    bool has_timeout = false;
    if (user_timeout_ts != 0) {
        struct eagleos_timespec ts;
        int rc = copy_from_user(&ts, user_timeout_ts, sizeof(ts));
        if (rc < 0) { return rc; }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) {
            return -EINVAL;
        }
        timeout_ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000LL);
        if (ts.tv_sec == 0 && ts.tv_nsec > 0 && timeout_ms == 0ULL) {
            timeout_ms = 1ULL;
        }
        has_timeout = true;
    }
    return sched_futex_wait(user_addr, expected, timeout_ms, has_timeout);
}

#define SYSCALL_SOCKADDR_MAX 128U

static int64_t sys_bind(int fd, uint64_t user_addr, size_t addrlen)
{
    if (user_addr == 0 || addrlen < sizeof(uint16_t) || addrlen > SYSCALL_SOCKADDR_MAX) {
        return -EINVAL;
    }
    uint8_t kaddr[SYSCALL_SOCKADDR_MAX];
    int rc = copy_from_user(kaddr, user_addr, addrlen);
    if (rc < 0) { return rc; }
    return net_sock_bind(sched_current_fd_table(), sched_current_cwd(), fd, kaddr, addrlen);
}

static int64_t sys_connect(int fd, uint64_t user_addr, size_t addrlen)
{
    if (user_addr == 0 || addrlen < sizeof(uint16_t) || addrlen > SYSCALL_SOCKADDR_MAX) {
        return -EINVAL;
    }
    uint8_t kaddr[SYSCALL_SOCKADDR_MAX];
    int rc = copy_from_user(kaddr, user_addr, addrlen);
    if (rc < 0) { return rc; }
    return net_sock_connect(sched_current_fd_table(), sched_current_cwd(), fd, kaddr, addrlen);
}

static int64_t sys_accept(int fd, uint64_t user_addr, uint64_t user_addrlen, uint32_t flags)
{
    uint8_t kaddr[SYSCALL_SOCKADDR_MAX];
    memset(kaddr, 0, sizeof(kaddr));
    uint32_t klen = 0U;
    bool want_addr = (user_addr != 0 && user_addrlen != 0);
    if (want_addr) {
        if (copy_from_user(&klen, user_addrlen, sizeof(klen)) < 0) { return -EFAULT; }
        if (klen > SYSCALL_SOCKADDR_MAX) { klen = SYSCALL_SOCKADDR_MAX; }
    }

    uint32_t out_len = klen;
    int newfd = net_sock_accept(sched_current_fd_table(), fd,
                                want_addr ? kaddr : NULL,
                                want_addr ? &out_len : NULL, flags);
    if (newfd < 0) { return newfd; }

    if (want_addr && klen > 0U) {
        uint32_t to_copy = (out_len < klen) ? out_len : klen;
        if (to_copy > 0U) { (void)copy_to_user(user_addr, kaddr, to_copy); }
        (void)copy_to_user(user_addrlen, &out_len, sizeof(out_len));
    }
    return newfd;
}

static int64_t sys_sendto(int fd, uint64_t user_buf, size_t len, uint32_t flags,
                          uint64_t user_addr, size_t addrlen)
{
    if (len > SYSCALL_IO_CHUNK) { len = SYSCALL_IO_CHUNK; }
    uint8_t *kbuf = NULL;
    if (len > 0U) {
        kbuf = (uint8_t *)kmalloc(len);
        if (kbuf == NULL) { return -ENOMEM; }
        int rc = copy_from_user(kbuf, user_buf, len);
        if (rc < 0) { kfree(kbuf); return rc; }
    }

    uint8_t kaddr[SYSCALL_SOCKADDR_MAX];
    const void *addr_ptr = NULL;
    if (user_addr != 0 && addrlen > 0U) {
        if (addrlen > SYSCALL_SOCKADDR_MAX) {
            if (kbuf != NULL) { kfree(kbuf); }
            return -EINVAL;
        }
        int rc = copy_from_user(kaddr, user_addr, addrlen);
        if (rc < 0) {
            if (kbuf != NULL) { kfree(kbuf); }
            return rc;
        }
        addr_ptr = kaddr;
    }

    int64_t sent = net_sock_sendto(sched_current_fd_table(), fd, kbuf, len, flags, addr_ptr, addrlen);
    if (kbuf != NULL) { kfree(kbuf); }
    return sent;
}

static int64_t sys_recvfrom(int fd, uint64_t user_buf, size_t len, uint32_t flags,
                            uint64_t user_addr, uint64_t user_addrlen)
{
    if (len > SYSCALL_IO_CHUNK) { len = SYSCALL_IO_CHUNK; }
    if (len > 0U && !vmm_check_user_range(sched_current_address_space(), user_buf, len, true)) {
        return -EFAULT;
    }

    uint8_t kaddr[SYSCALL_SOCKADDR_MAX];
    memset(kaddr, 0, sizeof(kaddr));
    uint32_t ulen = 0U;
    bool want_addr = (user_addr != 0 && user_addrlen != 0);
    if (want_addr) {
        int rc = copy_from_user(&ulen, user_addrlen, sizeof(ulen));
        if (rc < 0) { return rc; }
        if (ulen > SYSCALL_SOCKADDR_MAX) { ulen = SYSCALL_SOCKADDR_MAX; }
    }

    uint8_t *kbuf = NULL;
    if (len > 0U) {
        kbuf = (uint8_t *)kmalloc(len);
        if (kbuf == NULL) { return -ENOMEM; }
    }

    uint32_t out_len = ulen;
    int64_t n = net_sock_recvfrom(sched_current_fd_table(), fd, kbuf, len, flags,
                                  want_addr ? kaddr : NULL,
                                  want_addr ? &out_len : NULL);
    if (n > 0 && kbuf != NULL) {
        int rc = copy_to_user(user_buf, kbuf, (size_t)n);
        if (rc < 0) { kfree(kbuf); return rc; }
    }
    if (kbuf != NULL) { kfree(kbuf); }

    if (n >= 0 && want_addr) {
        uint32_t to_copy = (out_len < ulen) ? out_len : ulen;
        if (to_copy > 0U) {
            int rc = copy_to_user(user_addr, kaddr, to_copy);
            if (rc < 0) { return rc; }
        }
        int rc = copy_to_user(user_addrlen, &out_len, sizeof(out_len));
        if (rc < 0) { return rc; }
    }
    return n;
}

static int64_t sys_getsockname_common(int fd, uint64_t user_addr, uint64_t user_addrlen, bool peer)
{
    if (user_addr == 0 || user_addrlen == 0) { return -EFAULT; }
    uint32_t ulen = 0U;
    int rc = copy_from_user(&ulen, user_addrlen, sizeof(ulen));
    if (rc < 0) { return rc; }
    if (ulen > SYSCALL_SOCKADDR_MAX) { ulen = SYSCALL_SOCKADDR_MAX; }

    uint8_t kaddr[SYSCALL_SOCKADDR_MAX];
    memset(kaddr, 0, sizeof(kaddr));
    uint32_t out_len = ulen;
    rc = peer ? net_sock_getpeername(sched_current_fd_table(), fd, kaddr, &out_len)
              : net_sock_getsockname(sched_current_fd_table(), fd, kaddr, &out_len);
    if (rc < 0) { return rc; }

    uint32_t to_copy = (out_len < ulen) ? out_len : ulen;
    if (to_copy > 0U) {
        rc = copy_to_user(user_addr, kaddr, to_copy);
        if (rc < 0) { return rc; }
    }
    return copy_to_user(user_addrlen, &out_len, sizeof(out_len));
}

static int64_t sys_setsockopt(int fd, int level, int optname, uint64_t user_val, size_t optlen)
{
    if (user_val == 0 || optlen == 0U || optlen > 64U) { return -EINVAL; }
    uint8_t kval[64];
    int rc = copy_from_user(kval, user_val, optlen);
    if (rc < 0) { return rc; }
    return net_sock_setsockopt(sched_current_fd_table(), fd, level, optname, kval, optlen);
}

static int64_t sys_getsockopt(int fd, int level, int optname, uint64_t user_val, uint64_t user_len)
{
    if (user_val == 0 || user_len == 0) { return -EFAULT; }
    uint32_t ulen = 0U;
    int rc = copy_from_user(&ulen, user_len, sizeof(ulen));
    if (rc < 0) { return rc; }
    if (ulen == 0U || ulen > 64U) { return -EINVAL; }

    uint8_t kval[64];
    memset(kval, 0, sizeof(kval));
    uint32_t out_len = ulen;
    rc = net_sock_getsockopt(sched_current_fd_table(), fd, level, optname, kval, &out_len);
    if (rc < 0) { return rc; }

    uint32_t to_copy = (out_len < ulen) ? out_len : ulen;
    if (to_copy > 0U) {
        rc = copy_to_user(user_val, kval, to_copy);
        if (rc < 0) { return rc; }
    }
    return copy_to_user(user_len, &out_len, sizeof(out_len));
}

static int64_t sys_socketpair(int domain, int type, int protocol, uint64_t user_fds_ptr)
{
    int fds[2] = { -1, -1 };
    int rc = unix_socketpair(sched_current_fd_table(), domain, type, protocol, fds);
    if (rc < 0) { return rc; }
    int copy_rc = copy_to_user(user_fds_ptr, fds, sizeof(fds));
    if (copy_rc < 0) {
        (void)vfs_close(sched_current_fd_table(), fds[0]);
        (void)vfs_close(sched_current_fd_table(), fds[1]);
        return copy_rc;
    }
    return 0;
}

static int64_t sys_poll(uint64_t user_fds, size_t nfds, int timeout_ms)
{
    if (nfds > VFS_MAX_FDS) { return -EINVAL; }
    struct eagleos_pollfd kfds[VFS_MAX_FDS];
    if (nfds > 0U) {
        int rc = copy_from_user(kfds, user_fds, nfds * sizeof(struct eagleos_pollfd));
        if (rc < 0) { return rc; }
    }

    uint64_t deadline = 0;
    if (timeout_ms > 0) {
        uint64_t ticks = ((uint64_t)timeout_ms * (uint64_t)TIMER_HZ + 999ULL) / 1000ULL;
        if (ticks == 0ULL) { ticks = 1ULL; }
        deadline = timer_get_ticks() + ticks;
    }

    struct vfs_fd_table *table = sched_current_fd_table();
    for (;;) {
        net_poll();
        int ready = 0;
        for (size_t i = 0; i < nfds; i++) {
            kfds[i].revents = 0;
            if (kfds[i].fd < 0) { continue; }
            int rev = vfs_poll_fd(table, kfds[i].fd, (uint32_t)(uint16_t)kfds[i].events);
            kfds[i].revents = (int16_t)rev;
            if (rev != 0) { ready++; }
        }

        if (ready > 0 || timeout_ms == 0) {
            if (nfds > 0U) {
                int rc = copy_to_user(user_fds, kfds, nfds * sizeof(struct eagleos_pollfd));
                if (rc < 0) { return rc; }
            }
            return ready;
        }

        if (timeout_ms > 0 && timer_get_ticks() >= deadline) {
            if (nfds > 0U) {
                int rc = copy_to_user(user_fds, kfds, nfds * sizeof(struct eagleos_pollfd));
                if (rc < 0) { return rc; }
            }
            return 0;
        }

        if (sched_has_pending_fatal_signal()) {
            return -EINTR;
        }

        uint64_t next_tick = timer_get_ticks() + 1ULL;
        if (timeout_ms > 0 && deadline < next_tick) { next_tick = deadline; }
        sched_wait_console_timeout(next_tick, true);
    }
}


static int64_t sys_net_info(uint32_t index, uint64_t user_out)
{
    if (user_out == 0) { return -EFAULT; }
    struct eagleos_net_info info;
    int rc = net_get_info(index, &info);
    if (rc < 0) { return rc; }
    return copy_to_user(user_out, &info, sizeof(info));
}

static int64_t sys_net_config(uint64_t user_cfg)
{
    if (user_cfg == 0) { return -EFAULT; }
    struct eagleos_net_config cfg;
    int rc = copy_from_user(&cfg, user_cfg, sizeof(cfg));
    if (rc < 0) { return rc; }
    cfg.name[sizeof(cfg.name) - 1U] = '\0';
    return net_apply_config(&cfg);
}

static int64_t sys_net_ping(uint64_t user_req)
{
    if (user_req == 0) { return -EFAULT; }
    struct eagleos_ping_req req;
    int rc = copy_from_user(&req, user_req, sizeof(req));
    if (rc < 0) { return rc; }
    rc = icmp_ping(&req);
    if (rc < 0) { return rc; }
    return copy_to_user(user_req, &req, sizeof(req));
}

int64_t syscall_dispatch(struct syscall_frame *frame)
{
    uint64_t num = frame->rax;
    uint64_t a1 = frame->rdi;
    uint64_t a2 = frame->rsi;
    uint64_t a3 = frame->rdx;
    uint64_t a4 = frame->r10;
    uint64_t a5 = frame->r8;
    uint64_t a6 = frame->r9;
    int64_t ret = -ENOSYS;

    switch (num) {
        case SYS_EXIT:      sched_exit_current((int)a1);
        case SYS_READ:      ret = sys_read((int)a1, a2, (size_t)a3); break;
        case SYS_WRITE:     ret = sys_write((int)a1, a2, (size_t)a3); break;
        case SYS_OPEN:      ret = sys_open(a1, (uint32_t)a2, (uint32_t)a3); break;
        case SYS_CLOSE:     ret = vfs_close(sched_current_fd_table(), (int)a1); break;
        case SYS_LSEEK:
            if (sys_isatty_fd((int)a1) == 0) {
                ret = -ESPIPE;
            } else {
                ret = vfs_lseek(sched_current_fd_table(), (int)a1, (int64_t)a2, (int)a3);
            }
            break;
        case SYS_STAT:      ret = sys_stat(a1, a2); break;
        case SYS_READDIR:   ret = sys_readdir(a1, (size_t)a2, a3); break;
        case SYS_MKDIR: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            ret = (rc < 0) ? rc : vfs_mkdir(sched_current_cwd(), path, (uint32_t)a2);
            break;
        }
        case SYS_UNLINK: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            ret = (rc < 0) ? rc : vfs_unlink(sched_current_cwd(), path);
            break;
        }
        case SYS_RMDIR: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            ret = (rc < 0) ? rc : vfs_rmdir(sched_current_cwd(), path);
            break;
        }
        case SYS_GETCWD:    ret = sys_getcwd(a1, (size_t)a2); break;
        case SYS_CHDIR: {
            char path[VFS_PATH_MAX];
            int rc = copy_user_string(path, sizeof(path), a1);
            ret = (rc < 0) ? rc : sched_set_current_cwd(path);
            break;
        }
        case SYS_GETPID:    ret = (int64_t)sched_current_pid(); break;
        case SYS_GETPPID:   ret = (int64_t)sched_current_ppid(); break;
        case SYS_SLEEP_MS:  sched_sleep_ms(a1 > 60000ULL ? 60000ULL : a1); ret = 0; break;
        case SYS_SPAWN:     ret = sys_spawn(a1, a2); break;
        case SYS_WAITPID:   ret = sys_waitpid((int)a1, a2, (uint32_t)a3); break;
        case SYS_UPTIME_MS: ret = (int64_t)(timer_get_ticks() * (1000ULL / TIMER_HZ)); break;
        case SYS_DUP:       ret = vfs_dup(sched_current_fd_table(), (int)a1); break;
        case SYS_DUP2:      ret = vfs_dup2(sched_current_fd_table(), (int)a1, (int)a2); break;
        case SYS_SYSCTL:    ret = kernel_sysctl((uint32_t)a1); break;
        case SYS_FORK:      ret = process_fork(frame); break;
        case SYS_EXECVE:    ret = sys_execve(a1, a2, a3); break;
        case SYS_PIPE:      ret = sys_pipe(a1); break;
        case SYS_BRK:       ret = process_brk(a1); break;
        case SYS_MMAP:      ret = process_mmap(a1, (size_t)a2, (uint32_t)a3, (uint32_t)a4, (int)a5, (int64_t)a6); break;
        case SYS_MUNMAP:    ret = process_munmap(a1, (size_t)a2); break;
        case SYS_KILL:      ret = sched_send_signal((int)a1, (int)a2); break;
        case SYS_SIGACTION: ret = sched_set_sigaction((int)a1, a2); break;
        case SYS_IOCTL:     ret = sys_ioctl((int)a1, (uint32_t)a2, a3); break;
        case SYS_LINK: {
            char oldp[VFS_PATH_MAX];
            char newp[VFS_PATH_MAX];
            int rc = copy_user_string(oldp, sizeof(oldp), a1);
            if (rc == 0) { rc = copy_user_string(newp, sizeof(newp), a2); }
            ret = (rc < 0) ? rc : vfs_link(sched_current_cwd(), oldp, newp);
            break;
        }
        case SYS_TCB_SET:       ret = sched_set_fs_base(a1); break;
        case SYS_FSTAT:         ret = sys_fstat((int)a1, a2); break;
        case SYS_FCNTL:         ret = vfs_fcntl(sched_current_fd_table(), (int)a1, (int)a2, a3); break;
        case SYS_CLOCK_GETTIME: ret = sys_clock_gettime((int)a1, a2); break;
        case SYS_GETDENTS:      ret = sys_getdents((int)a1, a2, (size_t)a3); break;
        case SYS_UNAME:         ret = sys_uname(a1); break;
        case SYS_GETUID:
        case SYS_GETEUID:
        case SYS_GETGID:
        case SYS_GETEGID:       ret = 0; break;
        case SYS_ACCESS:        ret = sys_access(a1, (int)a2); break;
        case SYS_ISATTY:        ret = sys_isatty_fd((int)a1); break;
        case SYS_MPROTECT:      ret = process_mprotect(a1, (size_t)a2, (uint32_t)a3); break;
        case SYS_FTRUNCATE:     ret = vfs_ftruncate(sched_current_fd_table(), (int)a1, a2); break;
        case SYS_RENAME: {
            char oldp[VFS_PATH_MAX];
            char newp[VFS_PATH_MAX];
            int rc = copy_user_string(oldp, sizeof(oldp), a1);
            if (rc == 0) { rc = copy_user_string(newp, sizeof(newp), a2); }
            ret = (rc < 0) ? rc : vfs_rename(sched_current_cwd(), oldp, newp);
            break;
        }
        case SYS_OPENAT:        ret = sys_openat((int)a1, a2, (uint32_t)a3, (uint32_t)a4); break;
        case SYS_FSTATAT:       ret = sys_fstatat((int)a1, a2, a3, (uint32_t)a4); break;
        case SYS_MKDIRAT:       ret = sys_mkdirat((int)a1, a2, (uint32_t)a3); break;
        case SYS_UNLINKAT:      ret = sys_unlinkat((int)a1, a2, (uint32_t)a3); break;
        case SYS_FACCESSAT:     ret = sys_faccessat((int)a1, a2, (int)a3, (uint32_t)a4); break;
        case SYS_RENAMEAT:      ret = sys_renameat((int)a1, a2, (int)a3, a4); break;
        case SYS_SIGPROCMASK:   ret = sys_sigprocmask((int)a1, a2, a3); break;
        case SYS_SETPGID:       ret = sched_setpgid((int)a1, (int)a2); break;
        case SYS_GETPGID:       ret = sched_getpgid((int)a1); break;
        case SYS_CLONE:         ret = process_clone_thread(a1, a2, a3); break;
        case SYS_THREAD_EXIT:   sched_exit_thread();
        case SYS_GETTID:        ret = (int64_t)sched_current_tid(); break;
        case SYS_FUTEX_WAIT:    ret = sys_futex_wait(a1, (int)a2, a3); break;
        case SYS_FUTEX_WAKE:    ret = sched_futex_wake(a1, (int)a2); break;
        case SYS_SOCKET:        ret = net_sock_create(sched_current_fd_table(), (int)a1, (int)a2, (int)a3); break;
        case SYS_BIND:          ret = sys_bind((int)a1, a2, (size_t)a3); break;
        case SYS_LISTEN:        ret = net_sock_listen(sched_current_fd_table(), (int)a1, (int)a2); break;
        case SYS_ACCEPT:        ret = sys_accept((int)a1, a2, a3, (uint32_t)a4); break;
        case SYS_CONNECT:       ret = sys_connect((int)a1, a2, (size_t)a3); break;
        case SYS_SOCKETPAIR:    ret = sys_socketpair((int)a1, (int)a2, (int)a3, a4); break;
        case SYS_SHUTDOWN:      ret = net_sock_shutdown(sched_current_fd_table(), (int)a1, (int)a2); break;
        case SYS_POLL:          ret = sys_poll(a1, (size_t)a2, (int)a3); break;
        case SYS_NET_INFO:      ret = sys_net_info((uint32_t)a1, a2); break;
        case SYS_NET_CONFIG:    ret = sys_net_config(a1); break;
        case SYS_NET_PING:      ret = sys_net_ping(a1); break;
        case SYS_SENDTO:        ret = sys_sendto((int)a1, a2, (size_t)a3, (uint32_t)a4, a5, (size_t)a6); break;
        case SYS_RECVFROM:      ret = sys_recvfrom((int)a1, a2, (size_t)a3, (uint32_t)a4, a5, a6); break;
        case SYS_GETSOCKNAME:   ret = sys_getsockname_common((int)a1, a2, a3, false); break;
        case SYS_GETPEERNAME:   ret = sys_getsockname_common((int)a1, a2, a3, true); break;
        case SYS_SETSOCKOPT:    ret = sys_setsockopt((int)a1, (int)a2, (int)a3, a4, (size_t)a5); break;
        case SYS_GETSOCKOPT:    ret = sys_getsockopt((int)a1, (int)a2, (int)a3, a4, a5); break;
        case SYS_UMOUNT: {
            char upath[VFS_PATH_MAX];
            int rc = copy_user_string(upath, sizeof(upath), a1);
            ret = (rc < 0) ? rc : vfs_umount(upath, (a2 & VFS_UMOUNT_FORCE) != 0ULL);
            break;
        }
        case SYS_GETRANDOM:     ret = sys_getrandom(a1, (size_t)a2, (uint32_t)a3); break;
        case SYS_CLOCK_SETTIME: ret = sys_clock_settime((int)a1, a2); break;
        default:                ret = -ENOSYS; break;
    }

    sched_check_pending_signals();
    return ret;
}
