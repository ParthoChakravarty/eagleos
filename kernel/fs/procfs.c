/*
 * EagleOS v0.22.0 — /proc Virtual Filesystem
 * Exposes live kernel & process telemetry in Linux-compatible text files:
 *   /proc/version, /proc/uptime, /proc/meminfo, /proc/cpuinfo, /proc/mounts,
 *   /proc/filesystems, /proc/devices, /proc/stat, /proc/self, and
 *   /proc/<pid>/{status,cmdline,stat}.
 */
#include <eagleos/procfs.h>
#include <eagleos/acpi.h>
#include <eagleos/blkdev.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/pmm.h>
#include <eagleos/pty.h>
#include <eagleos/sched.h>
#include <eagleos/smp.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PROC_BUF_CAP 4096U

enum proc_kind {
    PROC_ROOT = 1,
    PROC_VERSION,
    PROC_UPTIME,
    PROC_MEMINFO,
    PROC_CPUINFO,
    PROC_MOUNTS,
    PROC_FILESYSTEMS,
    PROC_DEVICES,
    PROC_STAT,
    PROC_POWER,
    PROC_PID_DIR,
    PROC_PID_STATUS,
    PROC_PID_CMDLINE,
    PROC_PID_STAT,
    PROC_PID_MAPS
};

struct proc_node_data {
    enum proc_kind kind;
    uint32_t pid;
};

struct proc_buf {
    char   data[PROC_BUF_CAP];
    size_t len;
};

static struct vfs_node proc_root_node;
static const struct vfs_ops proc_file_ops;
static const struct vfs_ops proc_pid_dir_ops;
static const struct vfs_ops proc_root_ops;

static void pb_putc(struct proc_buf *b, char c)
{
    if (b->len + 1U < PROC_BUF_CAP) {
        b->data[b->len++] = c;
        b->data[b->len] = '\0';
    }
}

static void pb_puts(struct proc_buf *b, const char *s)
{
    if (s == NULL) { return; }
    while (*s != '\0' && b->len + 1U < PROC_BUF_CAP) {
        b->data[b->len++] = *s++;
    }
    b->data[b->len] = '\0';
}

static void pb_put_u64(struct proc_buf *b, uint64_t val)
{
    char tmp[24];
    size_t n = 0U;
    if (val == 0ULL) { pb_putc(b, '0'); return; }
    while (val > 0ULL && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    }
    while (n > 0U) { pb_putc(b, tmp[--n]); }
}

static void pb_put_hex64(struct proc_buf *b, uint64_t val, int digits)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--) {
        pb_putc(b, hx[(val >> (i * 4)) & 0xFU]);
    }
}

static void pb_put_u64_pad2(struct proc_buf *b, uint64_t val)
{
    if (val < 10ULL) { pb_putc(b, '0'); }
    pb_put_u64(b, val);
}

static bool parse_u32_decimal(const char *s, uint32_t *out)
{
    if (s == NULL || s[0] < '0' || s[0] > '9') { return false; }
    uint64_t v = 0ULL;
    for (size_t i = 0U; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') { return false; }
        v = v * 10ULL + (uint64_t)(uint8_t)(s[i] - '0');
        if (v > 0xFFFFFFFFULL) { return false; }
    }
    *out = (uint32_t)v;
    return true;
}

static void proc_cpuid(uint32_t leaf, uint32_t sub,
                       uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
#if defined(__x86_64__)
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
#else
    (void)leaf; (void)sub;
    *a = *b = *c = *d = 0U;
#endif
}

static void store_le32(char *dst, uint32_t v)
{
    dst[0] = (char)(v & 0xFFU);
    dst[1] = (char)((v >> 8) & 0xFFU);
    dst[2] = (char)((v >> 16) & 0xFFU);
    dst[3] = (char)((v >> 24) & 0xFFU);
}

static char proc_state_char(enum kthread_state st)
{
    switch (st) {
        case KTHREAD_RUNNING:  return 'R';
        case KTHREAD_READY:    return 'R';
        case KTHREAD_SLEEPING: return 'S';
        case KTHREAD_BLOCKED:  return 'S';
        case KTHREAD_ZOMBIE:   return 'Z';
        default:               return 'X';
    }
}

static bool find_pid_info(uint32_t pid, struct kthread_info *out)
{
    struct kthread_info *snap = (struct kthread_info *)kmalloc(SCHED_MAX_THREADS * sizeof(*snap));
    if (snap == NULL) { return false; }
    size_t n = sched_snapshot(snap, SCHED_MAX_THREADS);
    bool found = false;
    for (size_t i = 0U; i < n; i++) {
        if (snap[i].pid == pid) {
            if (out != NULL) { *out = snap[i]; }
            found = true;
            break;
        }
    }
    kfree(snap);
    return found;
}

static void format_proc_content(const struct proc_node_data *pd, struct proc_buf *b)
{
    b->len = 0U;
    b->data[0] = '\0';

    switch (pd->kind) {
        case PROC_VERSION:
            pb_puts(b, "EagleOS version 0.22.0 (x86_64) #1 PREEMPT\n");
            break;

        case PROC_UPTIME: {
            uint64_t ticks = timer_get_ticks();
            uint64_t sec = ticks / TIMER_HZ;
            uint64_t cs  = ((ticks % TIMER_HZ) * 100ULL) / TIMER_HZ;
            pb_put_u64(b, sec); pb_putc(b, '.'); pb_put_u64_pad2(b, cs);
            pb_putc(b, ' ');
            pb_put_u64(b, sec); pb_putc(b, '.'); pb_put_u64_pad2(b, cs);
            pb_putc(b, '\n');
            break;
        }

        case PROC_MEMINFO: {
            uint64_t tot_kb  = pmm_is_initialized() ? (pmm_total_pages() * (PMM_PAGE_SIZE / 1024ULL)) : 0ULL;
            uint64_t free_kb = pmm_is_initialized() ? (pmm_free_pages() * (PMM_PAGE_SIZE / 1024ULL)) : 0ULL;
            uint64_t used_kb = (tot_kb >= free_kb) ? (tot_kb - free_kb) : 0ULL;
            struct heap_stats hs;
            memset(&hs, 0, sizeof(hs));
            (void)heap_get_stats(&hs);

            pb_puts(b, "MemTotal:       "); pb_put_u64(b, tot_kb); pb_puts(b, " kB\n");
            pb_puts(b, "MemFree:        "); pb_put_u64(b, free_kb); pb_puts(b, " kB\n");
            pb_puts(b, "MemAvailable:   "); pb_put_u64(b, free_kb); pb_puts(b, " kB\n");
            pb_puts(b, "MemUsed:        "); pb_put_u64(b, used_kb); pb_puts(b, " kB\n");
            pb_puts(b, "KernelHeapMap:  "); pb_put_u64(b, (uint64_t)hs.mapped_bytes / 1024ULL); pb_puts(b, " kB\n");
            pb_puts(b, "KernelHeapUsed: "); pb_put_u64(b, (uint64_t)hs.used_bytes / 1024ULL); pb_puts(b, " kB\n");
            break;
        }

        case PROC_CPUINFO: {
            uint32_t a = 0U, bb = 0U, c = 0U, d = 0U;
            char vendor[13];
            proc_cpuid(0U, 0U, &a, &bb, &c, &d);
            store_le32(&vendor[0], bb);
            store_le32(&vendor[4], d);
            store_le32(&vendor[8], c);
            vendor[12] = '\0';

            char brand[49];
            strlcpy(brand, "x86-64 Processor", sizeof(brand));
            uint32_t max_ext = 0U;
            proc_cpuid(0x80000000U, 0U, &max_ext, &bb, &c, &d);
            if (max_ext >= 0x80000004U) {
                for (uint32_t i = 0U; i < 3U; i++) {
                    uint32_t a2 = 0U, b2 = 0U, c2 = 0U, d2 = 0U;
                    proc_cpuid(0x80000002U + i, 0U, &a2, &b2, &c2, &d2);
                    store_le32(&brand[i * 16U + 0U], a2);
                    store_le32(&brand[i * 16U + 4U], b2);
                    store_le32(&brand[i * 16U + 8U], c2);
                    store_le32(&brand[i * 16U + 12U], d2);
                }
                brand[48] = '\0';
            }

            proc_cpuid(1U, 0U, &a, &bb, &c, &d);
            uint32_t stepping = a & 0x0FU;
            uint32_t model    = ((a >> 4) & 0x0FU) | (((a >> 16) & 0x0FU) << 4);
            uint32_t family   = ((a >> 8) & 0x0FU) + ((a >> 20) & 0xFFU);

            const char *trimmed = brand;
            while (*trimmed == ' ') { trimmed++; }

            size_t ncpus = smp_detected_count();
            if (ncpus == 0U) { ncpus = 1U; }
            for (size_t ci = 0U; ci < ncpus; ci++) {
                struct smp_cpu_info sci;
                bool have = smp_get_cpu_info(ci, &sci);
                if (have && !sci.online) { continue; }
                uint32_t apic_id = have ? sci.lapic_id : 0U;

                pb_puts(b, "processor\t: "); pb_put_u64(b, (uint64_t)ci); pb_putc(b, '\n');
                pb_puts(b, "vendor_id\t: "); pb_puts(b, vendor); pb_putc(b, '\n');
                pb_puts(b, "cpu family\t: "); pb_put_u64(b, family); pb_putc(b, '\n');
                pb_puts(b, "model\t\t: "); pb_put_u64(b, model); pb_putc(b, '\n');
                pb_puts(b, "model name\t: "); pb_puts(b, trimmed); pb_putc(b, '\n');
                pb_puts(b, "stepping\t: "); pb_put_u64(b, stepping); pb_putc(b, '\n');
                pb_puts(b, "apicid\t\t: "); pb_put_u64(b, apic_id); pb_putc(b, '\n');
                pb_puts(b, "flags\t\t: fpu sse sse2 pae pat apic nx lm syscall");
                if ((c & (1U << 20)) != 0U) { pb_puts(b, " sse4_2"); }
                if ((c & (1U << 28)) != 0U) { pb_puts(b, " avx"); }
                pb_puts(b, "\n\n");
            }
            break;
        }

        case PROC_MOUNTS: {
            size_t cnt = vfs_mount_count();
            for (size_t i = 0U; i < cnt; i++) {
                struct vfs_mount_info mi;
                if (vfs_get_mount_info(i, &mi)) {
                    pb_puts(b, mi.device[0] != '\0' ? mi.device : "none");
                    pb_putc(b, ' ');
                    pb_puts(b, mi.path);
                    pb_putc(b, ' ');
                    pb_puts(b, mi.fs_type);
                    pb_puts(b, " rw 0 0\n");
                }
            }
            break;
        }

        case PROC_FILESYSTEMS:
            pb_puts(b, "nodev\tramfs\n");
            pb_puts(b, "nodev\tdevfs\n");
            pb_puts(b, "nodev\tshmfs\n");
            pb_puts(b, "nodev\tprocfs\n");
            pb_puts(b, "\text2\n");
            pb_puts(b, "\tfat32\n");
            break;

        case PROC_DEVICES: {
            pb_puts(b, "Character devices:\n");
            pb_puts(b, "  1 null\n  1 zero\n  5 tty\n  5 ptmx\n 13 input\n 29 fb\n116 audio\n136 pts\n");
            pb_puts(b, "\nBlock devices:\n");
            size_t nb = blkdev_count();
            for (size_t i = 0U; i < nb; i++) {
                struct blkdev *bd = blkdev_get(i);
                if (bd != NULL) {
                    pb_puts(b, "  8 "); pb_puts(b, bd->name); pb_putc(b, '\n');
                }
            }
            break;
        }

        case PROC_STAT: {
            struct kthread_info *snap = (struct kthread_info *)kmalloc(SCHED_MAX_THREADS * sizeof(*snap));
            size_t n = (snap != NULL) ? sched_snapshot(snap, SCHED_MAX_THREADS) : 0U;
            uint64_t running = 0ULL;
            uint64_t total_ticks = timer_get_ticks();
            for (size_t i = 0U; i < n; i++) {
                if (snap[i].state == KTHREAD_RUNNING || snap[i].state == KTHREAD_READY) {
                    running++;
                }
            }
            if (snap != NULL) { kfree(snap); }

            size_t ncpus = smp_detected_count();
            uint64_t sum_busy = 0ULL, sum_idle = 0ULL, sum_ctxt = 0ULL;
            for (size_t ci = 0U; ci < ncpus; ci++) {
                struct smp_cpu_info sci;
                if (smp_get_cpu_info(ci, &sci) && sci.online) {
                    sum_busy += sci.busy_ticks;
                    sum_idle += sci.idle_ticks;
                    sum_ctxt += sci.ctx_switches;
                }
            }
            if (sum_busy == 0ULL && sum_idle == 0ULL) { sum_busy = total_ticks; }

            /* Linux-compatible /proc/stat: user nice system idle iowait irq softirq ... */
            pb_puts(b, "cpu  "); pb_put_u64(b, sum_busy); pb_puts(b, " 0 0 ");
            pb_put_u64(b, sum_idle); pb_puts(b, " 0 0 0 0 0 0\n");
            for (size_t ci = 0U; ci < ncpus; ci++) {
                struct smp_cpu_info sci;
                if (!smp_get_cpu_info(ci, &sci) || !sci.online) { continue; }
                uint64_t cb = sci.busy_ticks;
                uint64_t id = sci.idle_ticks;
                if (cb == 0ULL && id == 0ULL) {
                    cb = (sci.timer_ticks > 0ULL || ci > 0U) ? sci.timer_ticks : total_ticks;
                }
                pb_puts(b, "cpu"); pb_put_u64(b, (uint64_t)ci); pb_putc(b, ' ');
                pb_put_u64(b, cb); pb_puts(b, " 0 0 ");
                pb_put_u64(b, id); pb_puts(b, " 0 0 0 0 0 0\n");
            }
            pb_puts(b, "ctxt "); pb_put_u64(b, sum_ctxt); pb_putc(b, '\n');
            pb_puts(b, "cpus_online "); pb_put_u64(b, (uint64_t)smp_online_count()); pb_putc(b, '\n');
            pb_puts(b, "tlb_shootdowns "); pb_put_u64(b, smp_total_tlb_shootdowns()); pb_putc(b, '\n');
            pb_puts(b, "processes "); pb_put_u64(b, (uint64_t)n); pb_putc(b, '\n');
            pb_puts(b, "procs_running "); pb_put_u64(b, running); pb_putc(b, '\n');
            pb_puts(b, "ptys_active "); pb_put_u64(b, (uint64_t)pty_active_count()); pb_putc(b, '\n');
            pb_puts(b, "demand_faults "); pb_put_u64(b, vmm_demand_fault_count()); pb_putc(b, '\n');
            break;
        }

        case PROC_POWER: {
            struct acpi_power_info pi;
            acpi_get_power_info(&pi);
            pb_puts(b, "profile: ");
            pb_puts(b, acpi_pm_profile_name(pi.pm_profile));
            pb_puts(b, " ("); pb_put_u64(b, pi.pm_profile); pb_puts(b, ")\n");
            pb_puts(b, "ac_online: "); pb_put_u64(b, pi.ac_online ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "battery_found: "); pb_put_u64(b, pi.battery_present ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "battery_pct: ");
            if (pi.battery_pct < 0) { pb_puts(b, "-1\n"); }
            else { pb_put_u64(b, (uint64_t)pi.battery_pct); pb_putc(b, '\n'); }
            pb_puts(b, "battery_state: ");
            if (!pi.battery_present) { pb_puts(b, "ac_only\n"); }
            else if (pi.battery_pct < 0) { pb_puts(b, "unknown_aml\n"); }
            else if (pi.battery_critical) { pb_puts(b, "critical\n"); }
            else if (pi.battery_charging) { pb_puts(b, "charging\n"); }
            else if (pi.battery_discharging) { pb_puts(b, "discharging\n"); }
            else { pb_puts(b, pi.ac_online ? "full\n" : "discharging\n"); }
            if (pi.battery_full_mwh > 0U) {
                pb_puts(b, "remaining_mwh: "); pb_put_u64(b, pi.battery_rem_mwh); pb_putc(b, '\n');
                pb_puts(b, "full_mwh: "); pb_put_u64(b, pi.battery_full_mwh); pb_putc(b, '\n');
                pb_puts(b, "rate_mw: "); pb_put_u64(b, pi.battery_rate_mw); pb_putc(b, '\n');
                pb_puts(b, "voltage_mv: "); pb_put_u64(b, pi.battery_voltage_mv); pb_putc(b, '\n');
            }
            pb_puts(b, "lid_open: "); pb_put_u64(b, pi.lid_open ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "aml_eval: "); pb_put_u64(b, pi.aml_ready ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "ac_adapter_aml: "); pb_put_u64(b, pi.ac_adapter_present ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "ec_present: "); pb_put_u64(b, pi.ec_present ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "ecdt_present: "); pb_put_u64(b, pi.ecdt_present ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "lid_present: "); pb_put_u64(b, pi.lid_present ? 1ULL : 0ULL); pb_putc(b, '\n');
            pb_puts(b, "s5_poweroff: "); pb_put_u64(b, pi.s5_poweroff ? 1ULL : 0ULL); pb_putc(b, '\n');
            break;
        }

        case PROC_PID_STATUS: {
            struct kthread_info ti;
            if (!find_pid_info(pd->pid, &ti)) { break; }
            pb_puts(b, "Name:\t"); pb_puts(b, ti.name); pb_putc(b, '\n');
            pb_puts(b, "State:\t"); pb_putc(b, proc_state_char(ti.state));
            pb_puts(b, " ("); pb_puts(b, kthread_state_name(ti.state)); pb_puts(b, ")\n");
            pb_puts(b, "Pid:\t"); pb_put_u64(b, ti.pid); pb_putc(b, '\n');
            pb_puts(b, "PPid:\t"); pb_put_u64(b, ti.ppid); pb_putc(b, '\n');
            pb_puts(b, "Pgid:\t"); pb_put_u64(b, ti.pgid); pb_putc(b, '\n');
            pb_puts(b, "Tid:\t"); pb_put_u64(b, ti.tid); pb_putc(b, '\n');
            pb_puts(b, "Mode:\t"); pb_puts(b, ti.is_user ? "user" : "kernel"); pb_putc(b, '\n');
            pb_puts(b, "Ticks:\t"); pb_put_u64(b, ti.ticks); pb_putc(b, '\n');
            pb_puts(b, "Switches:\t"); pb_put_u64(b, ti.switches); pb_putc(b, '\n');
            break;
        }

        case PROC_PID_CMDLINE: {
            struct kthread_info ti;
            if (find_pid_info(pd->pid, &ti)) {
                pb_puts(b, ti.name);
                pb_putc(b, '\n');
            }
            break;
        }

        case PROC_PID_STAT: {
            struct kthread_info ti;
            if (!find_pid_info(pd->pid, &ti)) { break; }
            pb_put_u64(b, ti.pid);
            pb_puts(b, " ("); pb_puts(b, ti.name); pb_puts(b, ") ");
            pb_putc(b, proc_state_char(ti.state));
            pb_putc(b, ' '); pb_put_u64(b, ti.ppid);
            pb_putc(b, ' '); pb_put_u64(b, ti.pgid);
            pb_puts(b, " 0 0 0 0 0 0 0 0 ");
            pb_put_u64(b, ti.ticks);
            pb_puts(b, " 0\n");
            break;
        }

        case PROC_PID_MAPS: {
            struct vmm_vma_info *vmas = (struct vmm_vma_info *)kmalloc(VMM_MAX_VMAS * sizeof(*vmas));
            if (vmas == NULL) { break; }
            size_t cnt = sched_snapshot_vmas(pd->pid, vmas, VMM_MAX_VMAS);
            for (size_t i = 0U; i < cnt; i++) {
                pb_put_hex64(b, vmas[i].start, 16);
                pb_putc(b, '-');
                pb_put_hex64(b, vmas[i].end, 16);
                pb_putc(b, ' ');
                pb_putc(b, (vmas[i].prot & VMA_PROT_READ)  ? 'r' : '-');
                pb_putc(b, (vmas[i].prot & VMA_PROT_WRITE) ? 'w' : '-');
                pb_putc(b, (vmas[i].prot & VMA_PROT_EXEC)  ? 'x' : '-');
                pb_putc(b, (vmas[i].flags & VMA_FLAG_SHARED) ? 's' : 'p');
                pb_putc(b, ' ');
                pb_put_hex64(b, vmas[i].file_offset, 8);
                pb_putc(b, ' ');
                if ((vmas[i].flags & VMA_FLAG_DEVICE) != 0U)      { pb_puts(b, "/dev/fb0"); }
                else if ((vmas[i].flags & VMA_FLAG_SHM) != 0U)    { pb_puts(b, "/dev/shm"); }
                else if ((vmas[i].flags & VMA_FLAG_STACK) != 0U)  { pb_puts(b, "[stack]"); }
                else if ((vmas[i].flags & VMA_FLAG_ELF) != 0U)    { pb_puts(b, "[elf]"); }
                else if ((vmas[i].flags & VMA_FLAG_FILE) != 0U)   { pb_puts(b, "[file]"); }
                else                                              { pb_puts(b, "[anon]"); }
                pb_putc(b, '\n');
            }
            kfree(vmas);
            break;
        }

        default:
            break;
    }
}

static struct vfs_node *alloc_proc_node(enum proc_kind kind, uint32_t pid,
                                        enum vfs_node_type type, uint32_t mode,
                                        const struct vfs_ops *ops, uint64_t ino)
{
    struct vfs_node *n = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    struct proc_node_data *pd = (struct proc_node_data *)kcalloc(1U, sizeof(struct proc_node_data));
    if (n == NULL || pd == NULL) {
        if (n != NULL) { kfree(n); }
        if (pd != NULL) { kfree(pd); }
        return NULL;
    }
    pd->kind = kind;
    pd->pid  = pid;
    n->ino      = ino;
    n->type     = type;
    n->mode     = mode;
    n->size     = 0U;
    n->nlink    = (type == VFS_TYPE_DIR) ? 2U : 1U;
    n->refcount = 1U;
    n->ops      = ops;
    n->fs_data  = pd;
    return n;
}

static void proc_node_release(struct vfs_node *node)
{
    if (node == NULL || node == &proc_root_node) { return; }
    if (node->fs_data != NULL) {
        kfree(node->fs_data);
        node->fs_data = NULL;
    }
    kfree(node);
}

static int64_t proc_file_read(struct vfs_node *node, uint64_t offset, void *buf, size_t count)
{
    if (node == NULL || node->fs_data == NULL || buf == NULL) { return -EINVAL; }
    struct proc_buf *pb = (struct proc_buf *)kmalloc(sizeof(struct proc_buf));
    if (pb == NULL) { return -ENOMEM; }

    format_proc_content((const struct proc_node_data *)node->fs_data, pb);
    if (offset >= (uint64_t)pb->len) {
        kfree(pb);
        return 0;
    }
    size_t avail = pb->len - (size_t)offset;
    size_t n = (count < avail) ? count : avail;
    memcpy(buf, pb->data + offset, n);
    kfree(pb);
    return (int64_t)n;
}

static const struct vfs_ops proc_file_ops = {
    .read    = proc_file_read,
    .release = proc_node_release
};

static int proc_pid_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || dir->fs_data == NULL || name == NULL || out == NULL) { return -EINVAL; }
    if (strcmp(name, ".") == 0) { vfs_node_ref(dir); *out = dir; return 0; }
    if (strcmp(name, "..") == 0) { vfs_node_ref(&proc_root_node); *out = &proc_root_node; return 0; }

    const struct proc_node_data *pd = (const struct proc_node_data *)dir->fs_data;
    if (!find_pid_info(pd->pid, NULL)) { return -ENOENT; }

    enum proc_kind kind;
    uint64_t sub_ino = 0ULL;
    if (strcmp(name, "status") == 0)       { kind = PROC_PID_STATUS;  sub_ino = 1ULL; }
    else if (strcmp(name, "cmdline") == 0) { kind = PROC_PID_CMDLINE; sub_ino = 2ULL; }
    else if (strcmp(name, "stat") == 0)    { kind = PROC_PID_STAT;    sub_ino = 3ULL; }
    else if (strcmp(name, "maps") == 0)    { kind = PROC_PID_MAPS;    sub_ino = 4ULL; }
    else { return -ENOENT; }

    struct vfs_node *fn = alloc_proc_node(kind, pd->pid, VFS_TYPE_FILE, 0444U,
                                          &proc_file_ops,
                                          0xFFFFE100ULL + ((uint64_t)pd->pid << 4) + sub_ino);
    if (fn == NULL) { return -ENOMEM; }
    *out = fn;
    return 0;
}

static int proc_pid_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || dir->fs_data == NULL || out == NULL) { return -EINVAL; }
    const struct proc_node_data *pd = (const struct proc_node_data *)dir->fs_data;
    uint64_t base = 0xFFFFE100ULL + ((uint64_t)pd->pid << 4);
    switch (index) {
        case 0:
            out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = 0555U; out->size = 0;
            strlcpy(out->name, ".", sizeof(out->name));
            return 0;
        case 1:
            out->ino = proc_root_node.ino; out->type = VFS_TYPE_DIR; out->mode = 0555U; out->size = 0;
            strlcpy(out->name, "..", sizeof(out->name));
            return 0;
        case 2:
            out->ino = base + 1ULL; out->type = VFS_TYPE_FILE; out->mode = 0444U; out->size = 0;
            strlcpy(out->name, "status", sizeof(out->name));
            return 0;
        case 3:
            out->ino = base + 2ULL; out->type = VFS_TYPE_FILE; out->mode = 0444U; out->size = 0;
            strlcpy(out->name, "cmdline", sizeof(out->name));
            return 0;
        case 4:
            out->ino = base + 3ULL; out->type = VFS_TYPE_FILE; out->mode = 0444U; out->size = 0;
            strlcpy(out->name, "stat", sizeof(out->name));
            return 0;
        case 5:
            out->ino = base + 4ULL; out->type = VFS_TYPE_FILE; out->mode = 0444U; out->size = 0;
            strlcpy(out->name, "maps", sizeof(out->name));
            return 0;
        default:
            return -ENOENT;
    }
}

static const struct vfs_ops proc_pid_dir_ops = {
    .lookup  = proc_pid_lookup,
    .readdir = proc_pid_readdir,
    .release = proc_node_release
};

struct proc_static_entry {
    const char    *name;
    enum proc_kind kind;
    uint64_t       ino;
};

static const struct proc_static_entry proc_static_files[] = {
    { "version",     PROC_VERSION,     0xFFFFE001ULL },
    { "uptime",      PROC_UPTIME,      0xFFFFE002ULL },
    { "meminfo",     PROC_MEMINFO,     0xFFFFE003ULL },
    { "cpuinfo",     PROC_CPUINFO,     0xFFFFE004ULL },
    { "mounts",      PROC_MOUNTS,      0xFFFFE005ULL },
    { "filesystems", PROC_FILESYSTEMS, 0xFFFFE006ULL },
    { "devices",     PROC_DEVICES,     0xFFFFE007ULL },
    { "stat",        PROC_STAT,        0xFFFFE008ULL },
    { "power",       PROC_POWER,       0xFFFFE009ULL }
};

#define PROC_STATIC_COUNT (sizeof(proc_static_files) / sizeof(proc_static_files[0]))

static int proc_root_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL) { return -EINVAL; }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vfs_node_ref(dir);
        *out = dir;
        return 0;
    }
    for (size_t i = 0U; i < PROC_STATIC_COUNT; i++) {
        if (strcmp(name, proc_static_files[i].name) == 0) {
            struct vfs_node *fn = alloc_proc_node(proc_static_files[i].kind, 0U,
                                                  VFS_TYPE_FILE, 0444U,
                                                  &proc_file_ops, proc_static_files[i].ino);
            if (fn == NULL) { return -ENOMEM; }
            *out = fn;
            return 0;
        }
    }

    uint32_t pid = 0U;
    if (strcmp(name, "self") == 0) {
        pid = sched_current_pid();
    } else if (!parse_u32_decimal(name, &pid)) {
        return -ENOENT;
    }

    if (!find_pid_info(pid, NULL)) { return -ENOENT; }
    struct vfs_node *dn = alloc_proc_node(PROC_PID_DIR, pid, VFS_TYPE_DIR, 0555U,
                                          &proc_pid_dir_ops,
                                          0xFFFFE100ULL + ((uint64_t)pid << 4));
    if (dn == NULL) { return -ENOMEM; }
    *out = dn;
    return 0;
}

static size_t collect_unique_pids(uint32_t *pids_out, size_t max_pids)
{
    struct kthread_info *snap = (struct kthread_info *)kmalloc(SCHED_MAX_THREADS * sizeof(*snap));
    if (snap == NULL) { return 0U; }
    size_t n = sched_snapshot(snap, SCHED_MAX_THREADS);
    size_t count = 0U;
    for (size_t i = 0U; i < n && count < max_pids; i++) {
        uint32_t pid = snap[i].pid;
        bool dup = false;
        for (size_t j = 0U; j < count; j++) {
            if (pids_out[j] == pid) { dup = true; break; }
        }
        if (!dup) { pids_out[count++] = pid; }
    }
    kfree(snap);
    return count;
}

static void u32_to_str(uint32_t v, char *out, size_t cap)
{
    char tmp[16];
    size_t n = 0U;
    if (v == 0U) {
        if (cap >= 2U) { out[0] = '0'; out[1] = '\0'; }
        return;
    }
    while (v > 0U && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    size_t o = 0U;
    while (n > 0U && o + 1U < cap) { out[o++] = tmp[--n]; }
    out[o] = '\0';
}

static int proc_root_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) { return -EINVAL; }
    if (index == 0U) {
        out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = 0555U; out->size = 0;
        strlcpy(out->name, ".", sizeof(out->name));
        return 0;
    }
    if (index == 1U) {
        out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = 0555U; out->size = 0;
        strlcpy(out->name, "..", sizeof(out->name));
        return 0;
    }
    size_t sidx = index - 2U;
    if (sidx < PROC_STATIC_COUNT) {
        out->ino  = proc_static_files[sidx].ino;
        out->type = VFS_TYPE_FILE;
        out->mode = 0444U;
        out->size = 0;
        strlcpy(out->name, proc_static_files[sidx].name, sizeof(out->name));
        return 0;
    }
    if (sidx == PROC_STATIC_COUNT) {
        out->ino  = 0xFFFFE00FULL;
        out->type = VFS_TYPE_DIR;
        out->mode = 0555U;
        out->size = 0;
        strlcpy(out->name, "self", sizeof(out->name));
        return 0;
    }

    size_t pidx = sidx - PROC_STATIC_COUNT - 1U;
    uint32_t pids[SCHED_MAX_THREADS];
    size_t np = collect_unique_pids(pids, SCHED_MAX_THREADS);
    if (pidx >= np) { return -ENOENT; }

    out->ino  = 0xFFFFE100ULL + ((uint64_t)pids[pidx] << 4);
    out->type = VFS_TYPE_DIR;
    out->mode = 0555U;
    out->size = 0;
    u32_to_str(pids[pidx], out->name, sizeof(out->name));
    return 0;
}

static const struct vfs_ops proc_root_ops = {
    .lookup  = proc_root_lookup,
    .readdir = proc_root_readdir
};

static struct vfs_node proc_root_node = {
    .ino      = 0xFFFFE000ULL,
    .type     = VFS_TYPE_DIR,
    .mode     = 0555U,
    .size     = 0,
    .nlink    = 2U,
    .refcount = 1U,
    .ops      = &proc_root_ops
};

struct vfs_node *procfs_create_root(void)
{
    vfs_node_ref(&proc_root_node);
    return &proc_root_node;
}
