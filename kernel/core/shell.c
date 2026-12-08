#include <eagleos/shell.h>
#include <eagleos/acpi.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/keyboard.h>
#include <eagleos/lapic.h>
#include <eagleos/panic.h>
#include <eagleos/pmm.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#include <stdint.h>
#include <stddef.h>

#define INPUT_CAPACITY 192
#define VERSION_STRING "0.4.0"

static char current_cwd[VFS_PATH_MAX] = "/";

static void write_u64(uint64_t value)
{
    char digits[24];
    size_t used = 0;

    if (value == 0) {
        console_putc('0');
        return;
    }

    while (value != 0 && used < sizeof(digits)) {
        digits[used++] = (char)('0' + (value % 10));
        value /= 10;
    }

    while (used > 0) {
        console_putc(digits[--used]);
    }
}

static void write_octal_mode(uint32_t mode)
{
    console_putc('0');
    console_putc((char)('0' + ((mode >> 6) & 7U)));
    console_putc((char)('0' + ((mode >> 3) & 7U)));
    console_putc((char)('0' + (mode & 7U)));
}

static void write_hex64(uint64_t value)
{
    static const char hex[] = "0123456789ABCDEF";
    console_write("0x");

    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t nibble = (uint8_t)((value >> shift) & 0xFU);
        if (nibble != 0 || started || shift == 0) {
            console_putc(hex[nibble]);
            started = true;
        }
    }
}

static void write_kib_or_mib(uint64_t bytes)
{
    if (bytes >= 1024ULL * 1024ULL) {
        write_u64(bytes / (1024ULL * 1024ULL));
        console_write(" MiB");
    } else {
        write_u64(bytes / 1024ULL);
        console_write(" KiB");
    }
}

static void write_mib_pages(uint64_t pages)
{
    write_u64((pages * PMM_PAGE_SIZE) / (1024ULL * 1024ULL));
    console_write(" MiB (");
    write_u64(pages);
    console_write(" pages)");
}

static const char *errno_string(int err)
{
    int code = (err < 0) ? -err : err;
    switch (code) {
        case ENOENT:       return "No such file or directory";
        case EEXIST:       return "File exists";
        case EISDIR:       return "Is a directory";
        case ENOTDIR:      return "Not a directory";
        case ENOTEMPTY:    return "Directory not empty";
        case EBADF:        return "Bad file descriptor";
        case EBUSY:        return "Device or resource busy";
        case EINVAL:       return "Invalid argument";
        case ENOMEM:       return "Out of memory";
        case EFBIG:        return "File too large";
        case ENAMETOOLONG: return "Filename too long";
        case EMFILE:       return "Too many open files";
        default:           return "I/O or kernel error";
    }
}

static void print_vfs_error(const char *cmd, const char *target, int rc)
{
    console_write(cmd);
    console_write(": ");
    if (target != NULL && target[0] != '\0') {
        console_write(target);
        console_write(": ");
    }
    console_write(errno_string(rc));
    console_putc('\n');
}

static uint64_t parse_u64(const char *s, bool *ok_out)
{
    if (s == NULL || *s == '\0') {
        if (ok_out != NULL) {
            *ok_out = false;
        }
        return 0;
    }

    uint64_t value = 0;
    while (*s >= '0' && *s <= '9') {
        uint64_t digit = (uint64_t)(*s - '0');
        if (value > (UINT64_MAX - digit) / 10ULL) {
            if (ok_out != NULL) {
                *ok_out = false;
            }
            return 0;
        }
        value = value * 10ULL + digit;
        s++;
    }

    if (ok_out != NULL) {
        *ok_out = (*s == '\0');
    }
    return value;
}

static void store_u32_le(char *destination, uint32_t value)
{
    destination[0] = (char)(value & 0xFF);
    destination[1] = (char)((value >> 8) & 0xFF);
    destination[2] = (char)((value >> 16) & 0xFF);
    destination[3] = (char)((value >> 24) & 0xFF);
}

static void cpuid(uint32_t leaf, uint32_t subleaf,
                  uint32_t *a, uint32_t *b,
                  uint32_t *c, uint32_t *d)
{
    __asm__ volatile (
        "cpuid"
        : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
        : "a"(leaf), "c"(subleaf)
        : "memory"
    );
}

static void command_cpu(void)
{
    uint32_t a, b, c, d;
    char vendor[13];

    cpuid(0, 0, &a, &b, &c, &d);
    store_u32_le(&vendor[0], b);
    store_u32_le(&vendor[4], d);
    store_u32_le(&vendor[8], c);
    vendor[12] = '\0';

    console_write("CPU vendor: ");
    console_write(vendor);
    console_putc('\n');

    uint32_t max_extended;
    cpuid(0x80000000U, 0, &max_extended, &b, &c, &d);

    if (max_extended >= 0x80000004U) {
        char brand[49];
        for (uint32_t i = 0; i < 3; i++) {
            uint32_t a2, b2, c2, d2;
            cpuid(0x80000002U + i, 0, &a2, &b2, &c2, &d2);
            store_u32_le(&brand[i * 16 + 0], a2);
            store_u32_le(&brand[i * 16 + 4], b2);
            store_u32_le(&brand[i * 16 + 8], c2);
            store_u32_le(&brand[i * 16 + 12], d2);
        }
        brand[48] = '\0';
        console_write("CPU model:  ");
        console_write(brand);
        console_putc('\n');
    }

    cpuid(1, 0, &a, &b, &c, &d);
    console_write("Family/model data: EAX=0x");
    static const char hex[] = "0123456789ABCDEF";
    for (int shift = 28; shift >= 0; shift -= 4) {
        console_putc(hex[(a >> shift) & 0xF]);
    }
    console_putc('\n');
}

static void command_memory(void)
{
    if (!pmm_is_initialized()) {
        console_write("Physical memory manager is unavailable.\n");
        return;
    }

    uint64_t total = pmm_total_pages();
    uint64_t free = pmm_free_pages();
    uint64_t used = total - free;

    console_write("PMM page size:  ");
    write_u64(PMM_PAGE_SIZE);
    console_write(" bytes\nUsable RAM:     ");
    write_mib_pages(total);
    console_write("\nCurrently free: ");
    write_mib_pages(free);
    console_write("\nAllocated now:  ");
    write_u64(used);
    console_write(" pages (");
    write_u64((used * PMM_PAGE_SIZE) / 1024ULL);
    console_write(" KiB)\n");

    struct pmm_memmap_summary map;
    if (pmm_get_memmap_summary(&map)) {
        console_write("Limine map (");
        write_u64(map.region_count);
        console_write(" regions): usable=");
        write_kib_or_mib(map.usable_bytes);
        console_write(", boot=");
        write_kib_or_mib(map.bootloader_reclaimable_bytes);
        console_write(", acpi=");
        write_kib_or_mib(map.acpi_reclaimable_bytes + map.acpi_nvs_bytes);
        console_write(", kernel=");
        write_kib_or_mib(map.kernel_and_modules_bytes);
        console_write(", fb=");
        write_kib_or_mib(map.framebuffer_bytes);
        console_write(", rsvd=");
        write_kib_or_mib(map.reserved_bytes);
        console_putc('\n');
    }

    struct heap_stats hs;
    if (heap_get_stats(&hs)) {
        console_write("Kernel heap:    mapped=");
        write_u64((uint64_t)hs.mapped_bytes / 1024ULL);
        console_write(" KiB, used=");
        write_u64((uint64_t)hs.used_bytes);
        console_write(" B, free=");
        write_u64((uint64_t)hs.free_bytes);
        console_write(" B (");
        write_u64((uint64_t)hs.active_allocations);
        console_write(" active)\n");
    }
}

static void command_heap(void)
{
    struct heap_stats hs;
    if (!heap_get_stats(&hs)) {
        console_write("Kernel heap is unavailable.\n");
        return;
    }

    console_write("Heap base:    ");
    write_hex64(vmm_heap_base());
    console_write("\nMapped size:  ");
    write_u64((uint64_t)hs.mapped_bytes / 1024ULL);
    console_write(" KiB (");
    write_u64((uint64_t)hs.mapped_bytes);
    console_write(" bytes)\nUsed payload: ");
    write_u64((uint64_t)hs.used_bytes);
    console_write(" bytes\nFree payload: ");
    write_u64((uint64_t)hs.free_bytes);
    console_write(" bytes\nBlocks:       ");
    write_u64((uint64_t)hs.block_count);
    console_write(" (");
    write_u64((uint64_t)hs.active_allocations);
    console_write(" active)\nIntegrity:    ");
    console_write(heap_validate() ? "OK\n" : "FAILED\n");
}

static void command_ps(void)
{
    if (!sched_is_initialized()) {
        console_write("Scheduler is unavailable.\n");
        return;
    }

    sched_reap_zombies();

    struct kthread_info list[SCHED_MAX_THREADS];
    size_t count = sched_snapshot(list, SCHED_MAX_THREADS);

    console_write("TID  STATE     TICKS    SWITCHES  NAME\n");
    for (size_t i = 0; i < count; i++) {
        write_u64(list[i].tid);
        console_write("    ");
        const char *st = kthread_state_name(list[i].state);
        console_write(st);
        size_t pad = (strlen(st) < 10U) ? (10U - strlen(st)) : 1U;
        while (pad-- > 0) {
            console_putc(' ');
        }
        write_u64(list[i].ticks);
        console_write("        ");
        write_u64(list[i].switches);
        console_write("         ");
        console_write(list[i].name);
        console_putc('\n');
    }
}

static void command_ls(const char *arg)
{
    if (!vfs_is_initialized()) {
        console_write("VFS is unavailable.\n");
        return;
    }

    const char *target = (arg != NULL && arg[0] != '\0') ? arg : current_cwd;
    struct vfs_stat st;
    int rc = vfs_stat(current_cwd, target, &st);
    if (rc < 0) {
        print_vfs_error("ls", target, rc);
        return;
    }

    if (st.st_type != VFS_TYPE_DIR) {
        console_putc('-');
        console_putc(' ');
        write_octal_mode(st.st_mode);
        console_putc(' ');
        write_u64(st.st_size);
        console_write(" B  ");
        console_write(target);
        console_putc('\n');
        return;
    }

    struct vfs_dirent ent;
    for (size_t idx = 0;; idx++) {
        rc = vfs_readdir(current_cwd, target, idx, &ent);
        if (rc < 0) {
            break;
        }
        console_putc(ent.type == VFS_TYPE_DIR ? 'd' : '-');
        console_putc(' ');
        write_octal_mode(ent.mode);
        console_putc(' ');
        write_u64(ent.size);
        console_write(ent.type == VFS_TYPE_DIR ? " items  " : " B      ");
        console_write(ent.name);
        if (ent.type == VFS_TYPE_DIR && strcmp(ent.name, ".") != 0 && strcmp(ent.name, "..") != 0) {
            console_putc('/');
        }
        console_putc('\n');
    }
}

static void command_cd(const char *arg)
{
    if (!vfs_is_initialized()) {
        console_write("VFS is unavailable.\n");
        return;
    }

    const char *target = (arg != NULL && arg[0] != '\0') ? arg : "/";
    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(current_cwd, target, normalized, sizeof(normalized));
    if (rc < 0) {
        print_vfs_error("cd", target, rc);
        return;
    }

    struct vfs_stat st;
    rc = vfs_stat("/", normalized, &st);
    if (rc < 0) {
        print_vfs_error("cd", target, rc);
        return;
    }
    if (st.st_type != VFS_TYPE_DIR) {
        print_vfs_error("cd", target, -ENOTDIR);
        return;
    }

    strlcpy(current_cwd, normalized, sizeof(current_cwd));
}

static void command_cat(const char *arg)
{
    if (arg == NULL || arg[0] == '\0') {
        console_write("Usage: cat PATH\n");
        return;
    }

    struct vfs_fd_table *fds = vfs_kernel_fd_table();
    int fd = vfs_open(fds, current_cwd, arg, VFS_O_RDONLY, 0);
    if (fd < 0) {
        print_vfs_error("cat", arg, fd);
        return;
    }

    char buf[129];
    bool ended_with_nl = true;
    for (;;) {
        int64_t n = vfs_read(fds, fd, buf, sizeof(buf) - 1U);
        if (n < 0) {
            print_vfs_error("cat", arg, (int)n);
            break;
        }
        if (n == 0) {
            break;
        }
        buf[n] = '\0';
        console_write(buf);
        ended_with_nl = (buf[n - 1] == '\n');
    }

    if (!ended_with_nl) {
        console_putc('\n');
    }
    (void)vfs_close(fds, fd);
}

static void command_stat(const char *arg)
{
    if (arg == NULL || arg[0] == '\0') {
        console_write("Usage: stat PATH\n");
        return;
    }

    struct vfs_stat st;
    int rc = vfs_stat(current_cwd, arg, &st);
    if (rc < 0) {
        print_vfs_error("stat", arg, rc);
        return;
    }

    console_write("Path:  ");
    console_write(arg);
    console_write("\nInode: ");
    write_u64(st.st_ino);
    console_write("\nType:  ");
    console_write(st.st_type == VFS_TYPE_DIR ? "directory" : "regular file");
    console_write("\nMode:  ");
    write_octal_mode(st.st_mode);
    console_write("\nLinks: ");
    write_u64(st.st_nlink);
    console_write("\nSize:  ");
    write_u64(st.st_size);
    console_write(st.st_type == VFS_TYPE_DIR ? " entries\n" : " bytes\n");
}

static void command_mkdir(const char *arg)
{
    if (arg == NULL || arg[0] == '\0') {
        console_write("Usage: mkdir PATH\n");
        return;
    }

    int rc = vfs_mkdir(current_cwd, arg, 0755U);
    if (rc < 0) {
        print_vfs_error("mkdir", arg, rc);
    }
}

static void command_touch(const char *arg)
{
    if (arg == NULL || arg[0] == '\0') {
        console_write("Usage: touch PATH\n");
        return;
    }

    struct vfs_fd_table *fds = vfs_kernel_fd_table();
    int fd = vfs_open(fds, current_cwd, arg, VFS_O_WRONLY | VFS_O_CREAT, 0644U);
    if (fd < 0) {
        print_vfs_error("touch", arg, fd);
        return;
    }
    (void)vfs_close(fds, fd);
}

static void command_write_file(char *args)
{
    if (args == NULL || args[0] == '\0') {
        console_write("Usage: write PATH TEXT\n");
        return;
    }

    char *path = args;
    char *text = path;
    while (*text != '\0' && *text != ' ' && *text != '\t') {
        text++;
    }
    if (*text != '\0') {
        *text++ = '\0';
        while (*text == ' ' || *text == '\t') {
            text++;
        }
    }

    struct vfs_fd_table *fds = vfs_kernel_fd_table();
    int fd = vfs_open(
        fds,
        current_cwd,
        path,
        VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC,
        0644U
    );
    if (fd < 0) {
        print_vfs_error("write", path, fd);
        return;
    }

    size_t len = strlen(text);
    if (len > 0) {
        int64_t written = vfs_write(fds, fd, text, len);
        if (written < 0) {
            print_vfs_error("write", path, (int)written);
            (void)vfs_close(fds, fd);
            return;
        }
    }
    (void)vfs_write(fds, fd, "\n", 1U);
    (void)vfs_close(fds, fd);
}

static void command_rm(const char *arg)
{
    if (arg == NULL || arg[0] == '\0') {
        console_write("Usage: rm PATH\n");
        return;
    }

    int rc = vfs_unlink(current_cwd, arg);
    if (rc < 0) {
        print_vfs_error("rm", arg, rc);
    }
}

static void command_rmdir(const char *arg)
{
    if (arg == NULL || arg[0] == '\0') {
        console_write("Usage: rmdir PATH\n");
        return;
    }

    int rc = vfs_rmdir(current_cwd, arg);
    if (rc < 0) {
        print_vfs_error("rmdir", arg, rc);
    }
}

static void command_sleep(const char *arg)
{
    bool ok = false;
    uint64_t ms = parse_u64(arg, &ok);
    if (!ok || ms > 60000ULL) {
        console_write("Usage: sleep MILLISECONDS (0..60000)\n");
        return;
    }

    uint64_t start = timer_get_ticks();
    sched_sleep_ms(ms);
    uint64_t elapsed = timer_get_ticks() - start;

    console_write("Slept for ");
    write_u64(elapsed * (1000ULL / TIMER_HZ));
    console_write(" ms (");
    write_u64(elapsed);
    console_write(" ticks).\n");
}

struct sched_test_ctx {
    volatile uint64_t spin_loops;
    volatile uint64_t sleeper_steps;
    volatile uint32_t stop_spinner;
};

/* CPU-bound worker that never yields: proves true timer preemption. */
static void test_spinner_worker(void *arg)
{
    struct sched_test_ctx *ctx = (struct sched_test_ctx *)arg;
    while (__atomic_load_n(&ctx->stop_spinner, __ATOMIC_ACQUIRE) == 0U) {
        __atomic_add_fetch(&ctx->spin_loops, 1ULL, __ATOMIC_RELAXED);
        __asm__ volatile ("pause" ::: "memory");
    }
}

/* Sleeping worker that exercises sched_sleep_ms and signals spinner to stop. */
static void test_sleeper_worker(void *arg)
{
    struct sched_test_ctx *ctx = (struct sched_test_ctx *)arg;
    for (int i = 0; i < 4; i++) {
        sched_sleep_ms(30ULL);
        __atomic_add_fetch(&ctx->sleeper_steps, 1ULL, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&ctx->stop_spinner, 1U, __ATOMIC_RELEASE);
}

static void command_selftest(void)
{
    console_write("Running EagleOS v" VERSION_STRING " self-tests...\n");

    /* 1. Spinlock test */
    spinlock_t test_lock = SPINLOCK_INIT;
    uint64_t irq_flags = spinlock_irq_save(&test_lock);
    bool locked_ok = spinlock_is_locked(&test_lock) && !spinlock_try_acquire(&test_lock);
    spinlock_irq_restore(&test_lock, irq_flags);
    bool unlocked_ok = !spinlock_is_locked(&test_lock);
    console_write("  [");
    console_write((locked_ok && unlocked_ok) ? "PASS" : "FAIL");
    console_write("] Spinlock acquire/try_acquire/release\n");

    /* 2. Kernel heap test (kmalloc, kcalloc, krealloc, coalescing, expansion) */
    struct heap_stats before_hs;
    struct heap_stats after_hs;
    bool heap_ok = heap_get_stats(&before_hs);

    if (heap_ok) {
        uint8_t *a = (uint8_t *)kmalloc(128U);
        uint8_t *b = (uint8_t *)kcalloc(64U, 4U);
        uint8_t *big = (uint8_t *)kmalloc(80U * 1024U);

        if (a == NULL || b == NULL || big == NULL) {
            heap_ok = false;
        } else {
            for (size_t i = 0; i < 256U; i++) {
                if (b[i] != 0U) {
                    heap_ok = false;
                }
            }
            memset(a, 0x5A, 128U);
            memset(big, 0xA5, 80U * 1024U);

            uint8_t *a2 = (uint8_t *)krealloc(a, 512U);
            if (a2 == NULL) {
                heap_ok = false;
                kfree(a);
            } else {
                for (size_t i = 0; i < 128U; i++) {
                    if (a2[i] != 0x5AU) {
                        heap_ok = false;
                    }
                }
                kfree(a2);
            }
            kfree(b);
            kfree(big);
        }

        if (!heap_validate() || !heap_get_stats(&after_hs) ||
            after_hs.active_allocations != before_hs.active_allocations ||
            after_hs.used_bytes != before_hs.used_bytes) {
            heap_ok = false;
        }
    }

    console_write("  [");
    console_write(heap_ok ? "PASS" : "FAIL");
    console_write("] Kernel heap alloc/calloc/realloc/expand/coalesce\n");

    /* 3. VMM user address space create/map/translate/unmap/destroy leak test */
    uint64_t free_before = pmm_free_pages();
    bool vmm_ok = false;
    struct vmm_address_space test_space;

    if (vmm_create_address_space(&test_space)) {
        void *page1 = pmm_alloc_page();
        void *page2 = pmm_alloc_page();
        if (page1 != NULL && page2 != NULL) {
            uint64_t p1 = pmm_virt_to_phys(page1);
            uint64_t p2 = pmm_virt_to_phys(page2);
            uint64_t va1 = 0x0000000000400000ULL;
            uint64_t va2 = 0x0000000000801000ULL;

            bool mapped =
                vmm_map_page_in(&test_space, va1, p1, VMM_FLAG_WRITABLE | VMM_FLAG_USER) &&
                vmm_map_page_in(&test_space, va2, p2, VMM_FLAG_WRITABLE | VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE);

            uint64_t t1 = 0;
            uint64_t t2 = 0;
            uint64_t unmapped_phys = 0;
            bool translated = mapped &&
                              vmm_translate(&test_space, va1 + 0x123ULL, &t1) &&
                              vmm_translate(&test_space, va2 + 0x45ULL, &t2) &&
                              t1 == (p1 + 0x123ULL) &&
                              t2 == (p2 + 0x45ULL);

            bool unmapped = translated &&
                            vmm_unmap_page_in(&test_space, va1, &unmapped_phys) &&
                            unmapped_phys == p1 &&
                            !vmm_translate(&test_space, va1, NULL);

            bool freed1 = pmm_free_page(page1);
            bool destroyed = vmm_destroy_address_space(&test_space, true);

            vmm_ok = unmapped && freed1 && destroyed &&
                     (pmm_free_pages() == free_before);
        } else {
            if (page1 != NULL) {
                (void)pmm_free_page(page1);
            }
            if (page2 != NULL) {
                (void)pmm_free_page(page2);
            }
            (void)vmm_destroy_address_space(&test_space, true);
        }
    }

    console_write("  [");
    console_write(vmm_ok ? "PASS" : "FAIL");
    console_write("] VMM address space map/translate/unmap/destroy (0 leaked pages)\n");

    /* 4. Preemptive kernel thread test */
    bool sched_ok = false;
    if (sched_is_initialized()) {
        struct heap_stats hs_s0;
        struct heap_stats hs_s1;
        bool got_s0 = heap_get_stats(&hs_s0);

        struct sched_test_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));

        int t_spin = kthread_create("test-spin", test_spinner_worker, &ctx, true);
        int t_sleep = kthread_create("test-sleep", test_sleeper_worker, &ctx, true);

        if (t_spin > 0 && t_sleep > 0) {
            int j1 = kthread_join(t_sleep);
            int j2 = kthread_join(t_spin);
            bool got_s1 = heap_get_stats(&hs_s1);

            sched_ok = (j1 == 0) && (j2 == 0) &&
                       (ctx.sleeper_steps == 4ULL) &&
                       (ctx.spin_loops > 0ULL) &&
                       got_s0 && got_s1 &&
                       (hs_s1.active_allocations == hs_s0.active_allocations) &&
                       heap_validate();
        }
    }

    console_write("  [");
    console_write(sched_ok ? "PASS" : "FAIL");
    console_write("] Preemptive scheduler create/preempt/sleep/join\n");

    /* 5. VFS / RAMFS / POSIX FD + dup + deferred unlink test */
    bool vfs_ok = false;
    if (vfs_is_initialized()) {
        struct vfs_fd_table *fds = vfs_kernel_fd_table();
        struct heap_stats hs_v0;
        struct heap_stats hs_v1;
        bool got_v0 = heap_get_stats(&hs_v0);

        struct vfs_stat osrel;
        bool has_initrd = (vfs_stat("/", "/etc/os-release", &osrel) == 0 && osrel.st_size > 0);

        int mk = vfs_mkdir("/", "/.selftest", 0755U);
        int fd1 = vfs_open(fds, "/", "/.selftest/data.txt",
                           VFS_O_RDWR | VFS_O_CREAT | VFS_O_TRUNC, 0644U);
        int fd2 = (fd1 >= 0) ? vfs_dup(fds, fd1) : -1;

        bool io_ok = false;
        if (mk == 0 && fd1 >= 0 && fd2 >= 0) {
            int64_t w1 = vfs_write(fds, fd1, "Hello ", 6U);
            /* Writing via dup'd fd2 must advance the shared open-file offset! */
            int64_t w2 = vfs_write(fds, fd2, "POSIX!", 6U);
            int64_t sk = vfs_lseek(fds, fd1, 0, VFS_SEEK_SET);

            /* Unlink while still open (POSIX deferred deletion). */
            int ul = vfs_unlink("/", "/.selftest/data.txt");

            char rbuf[16];
            memset(rbuf, 0, sizeof(rbuf));
            int64_t rd = vfs_read(fds, fd2, rbuf, 12U);

            io_ok = (w1 == 6) && (w2 == 6) && (sk == 0) && (ul == 0) &&
                    (rd == 12) && (strcmp(rbuf, "Hello POSIX!") == 0);
        }

        if (fd2 >= 0) {
            (void)vfs_close(fds, fd2);
        }
        if (fd1 >= 0) {
            (void)vfs_close(fds, fd1);
        }
        int rm_dir = vfs_rmdir("/", "/.selftest");
        bool got_v1 = heap_get_stats(&hs_v1);

        vfs_ok = has_initrd && io_ok && (rm_dir == 0) &&
                 got_v0 && got_v1 &&
                 (hs_v1.active_allocations == hs_v0.active_allocations) &&
                 heap_validate();
    }

    console_write("  [");
    console_write(vfs_ok ? "PASS" : "FAIL");
    console_write("] VFS/RAMFS/initramfs POSIX open/dup/lseek/unlink/rmdir\n");

    console_write("Self-test summary: ");
    console_write((locked_ok && unlocked_ok && heap_ok && vmm_ok && sched_ok && vfs_ok)
                      ? "ALL PASSED\n"
                      : "FAILED\n");
}

static void command_uptime(void)
{
    uint64_t ticks = timer_get_ticks();
    uint64_t seconds = timer_get_seconds();
    console_write("Uptime: ");
    write_u64(seconds / 3600);
    console_write("h ");
    write_u64((seconds / 60) % 60);
    console_write("m ");
    write_u64(seconds % 60);
    console_write("s (");
    write_u64(ticks);
    console_write(" ticks, 100 Hz ");
    console_write(timer_using_apic() ? "LAPIC timer" : "PIT timer");
    console_write(")\n");
}

static void command_apic(void)
{
    console_write("Interrupt controller: ");
    console_write(irq_is_apic_mode() ? "APIC (LAPIC + IOAPIC, 8259 PIC masked)\n"
                                     : "Legacy 8259 PIC fallback\n");

    if (lapic_is_initialized()) {
        console_write("Local APIC: ");
        if (lapic_is_x2apic()) {
            console_write("x2APIC (MSR)");
        } else {
            console_write("xAPIC MMIO ");
            write_hex64(lapic_get_phys_base());
        }
        console_write(", BSP ID=");
        write_u64(lapic_get_id());
        console_putc('\n');

        if (timer_using_apic()) {
            console_write("LAPIC timer: ");
            write_u64(lapic_get_ticks_per_10ms());
            console_write(" ticks per 10 ms (div 16)\n");
        }
    }

    const struct acpi_apic_info *info = acpi_get_apic_info();
    if (info != NULL) {
        console_write("ACPI MADT CPUs: ");
        write_u64(info->cpu_count);
        console_putc('\n');
    }

    if (ioapic_is_initialized()) {
        size_t count = ioapic_get_count();
        for (size_t i = 0; i < count; i++) {
            uint8_t id = 0;
            uint64_t phys = 0;
            uint32_t gsi_base = 0;
            uint32_t pins = 0;
            if (ioapic_get_details(i, &id, &phys, &gsi_base, &pins)) {
                console_write("IOAPIC #");
                write_u64(id);
                console_write(": ");
                write_hex64(phys);
                console_write(" (GSI ");
                write_u64(gsi_base);
                console_write("-");
                write_u64(gsi_base + pins - 1U);
                console_write(")\n");
            }
        }
    }
}

static void command_help(void)
{
    console_write("Built-in commands:\n");
    console_write("  help, about, version, clear, echo TEXT, cpu, apic, mem, heap\n");
    console_write("  ps, sleep MS, uptime, alloc, selftest, panic now, reboot, halt\n");
    console_write("  pwd, cd [PATH], ls [PATH], cat PATH, stat PATH\n");
    console_write("  mkdir PATH, touch PATH, write PATH TEXT, rm PATH, rmdir PATH\n");
}

static void command_reboot(void)
{
    console_write("Requesting reboot...\n");
    __asm__ volatile ("cli" ::: "memory");

    /* Legacy 8042 reset pulse. */
    uint8_t value;
    __asm__ volatile ("inb $0x64, %0" : "=a"(value));
    for (uint32_t i = 0; i < 100000; i++) {
        __asm__ volatile ("pause");
    }
    __asm__ volatile ("outb %0, $0x64" : : "a"((uint8_t)0xFE) : "memory");

    /* PCI / ICH9 (QEMU q35) reset control register fallback. */
    __asm__ volatile ("outb %0, %1" : : "a"((uint8_t)0x06), "Nd"((uint16_t)0x0CF9) : "memory");

    for (;;) {
        __asm__ volatile ("hlt");
    }
}

static void command_halt(void)
{
    console_write("EagleOS halted. It is safe to power off the machine.\n");
    __asm__ volatile ("cli" ::: "memory");
    for (;;) {
        __asm__ volatile ("hlt");
    }
}

static void lowercase(char *text)
{
    while (*text != '\0') {
        if (*text >= 'A' && *text <= 'Z') {
            *text = (char)(*text - 'A' + 'a');
        }
        text++;
    }
}

static void execute_command(char *line)
{
    char *command = line;
    while (*command == ' ' || *command == '\t') {
        command++;
    }

    if (*command == '\0') {
        return;
    }

    char *arguments = command;
    while (*arguments != '\0' && *arguments != ' ' && *arguments != '\t') {
        arguments++;
    }

    if (*arguments != '\0') {
        *arguments++ = '\0';
        while (*arguments == ' ' || *arguments == '\t') {
            arguments++;
        }
    }

    lowercase(command);

    if (strcmp(command, "help") == 0) {
        command_help();
    } else if (strcmp(command, "about") == 0) {
        console_write("EagleOS is an experimental x86-64 operating system.\n");
        console_write("Independent Unix-like kernel targeting POSIX.1-2024 + mlibc.\n");
        console_write("v0.4.0 adds preemptive kernel threads, VFS, RAMFS, and USTAR initramfs.\n");
    } else if (strcmp(command, "version") == 0 || strcmp(command, "ver") == 0) {
        console_write("EagleOS v" VERSION_STRING " (x86_64");
#ifdef EAGLEOS_DEBUG
        console_write(", debug");
#else
        console_write(", release");
#endif
        console_write(")\n");
    } else if (strcmp(command, "clear") == 0) {
        console_clear();
    } else if (strcmp(command, "echo") == 0) {
        console_write(arguments);
        console_putc('\n');
    } else if (strcmp(command, "cpu") == 0) {
        command_cpu();
    } else if (strcmp(command, "apic") == 0) {
        command_apic();
    } else if (strcmp(command, "mem") == 0) {
        command_memory();
    } else if (strcmp(command, "heap") == 0) {
        command_heap();
    } else if (strcmp(command, "ps") == 0) {
        command_ps();
    } else if (strcmp(command, "sleep") == 0) {
        command_sleep(arguments);
    } else if (strcmp(command, "pwd") == 0) {
        console_write(current_cwd);
        console_putc('\n');
    } else if (strcmp(command, "cd") == 0) {
        command_cd(arguments);
    } else if (strcmp(command, "ls") == 0) {
        command_ls(arguments);
    } else if (strcmp(command, "cat") == 0) {
        command_cat(arguments);
    } else if (strcmp(command, "stat") == 0) {
        command_stat(arguments);
    } else if (strcmp(command, "mkdir") == 0) {
        command_mkdir(arguments);
    } else if (strcmp(command, "touch") == 0) {
        command_touch(arguments);
    } else if (strcmp(command, "write") == 0) {
        command_write_file(arguments);
    } else if (strcmp(command, "rm") == 0) {
        command_rm(arguments);
    } else if (strcmp(command, "rmdir") == 0) {
        command_rmdir(arguments);
    } else if (strcmp(command, "selftest") == 0) {
        command_selftest();
    } else if (strcmp(command, "uptime") == 0) {
        command_uptime();
    } else if (strcmp(command, "alloc") == 0) {
        void *page = pmm_alloc_page();
        if (page == NULL) {
            console_write("Allocation failed: no free physical pages.\n");
        } else if (pmm_free_page(page)) {
            console_write("Allocated, zeroed, and released one 4 KiB page. OK\n");
        } else {
            console_write("Page allocated, but release was rejected.\n");
        }
    } else if (strcmp(command, "panic") == 0) {
        if (strcmp(arguments, "now") == 0) {
            PANIC("Manual panic requested from shell");
        } else {
            console_write("Usage: panic now\n");
        }
    } else if (strcmp(command, "reboot") == 0) {
        command_reboot();
    } else if (strcmp(command, "halt") == 0) {
        command_halt();
    } else {
        console_write("Unknown command: ");
        console_write(command);
        console_write("\nType 'help' for available commands.\n");
    }
}

static void print_prompt(void)
{
    console_write("eagle:");
    console_write(current_cwd);
    console_write("> ");
}

__attribute__((noreturn))
void shell_run(bool keyboard_available)
{
    char input[INPUT_CAPACITY];
    size_t length = 0;

    console_write("\nEagleOS interactive shell ready. Type 'help'.\n\n");
    if (!keyboard_available) {
        console_write("PS/2 keyboard unavailable; use the COM1 serial console.\n");
    }

    print_prompt();

    for (;;) {
        char character = '\0';
        bool received = false;

        __asm__ volatile ("cli" ::: "memory");

        if (keyboard_available && keyboard_poll(&character)) {
            received = true;
        } else if (serial_try_getc(&character)) {
            received = true;
        }

        if (!received) {
            if (sched_has_ready_work()) {
                __asm__ volatile ("sti" ::: "memory");
                sched_yield();
            } else if (irq_is_apic_mode() || timer_get_ticks() >= 2ULL) {
                /* Atomic interrupt enable + halt closes lost-wakeup races. */
                __asm__ volatile ("sti\n\thlt" ::: "memory");
            } else {
                __asm__ volatile ("sti\n\tpause" ::: "memory");
            }
            continue;
        }

        __asm__ volatile ("sti" ::: "memory");

        if (character == '\r') {
            character = '\n';
        }

        if (character == '\n') {
            console_putc('\n');
            input[length] = '\0';
            execute_command(input);
            length = 0;
            print_prompt();
            continue;
        }

        if (character == '\b') {
            if (length > 0) {
                length--;
                input[length] = '\0';
                console_putc('\b');
            }
            continue;
        }

        if (character >= 0x20 && character <= 0x7E &&
            length < INPUT_CAPACITY - 1) {
            input[length++] = character;
            console_putc(character);
        }
    }
}
