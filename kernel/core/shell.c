#include <eagleos/shell.h>
#include <eagleos/acpi.h>
#include <eagleos/nvme.h>
#include <eagleos/blkdev.h>
#include <eagleos/framebuffer.h>
#include <eagleos/net.h>
#include <eagleos/pci.h>
#include <eagleos/i2c.h>
#include <eagleos/i2c_hid.h>
#include <eagleos/hda.h>
#include <eagleos/usb.h>
#include <eagleos/mouse.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/keyboard.h>
#include <eagleos/lapic.h>
#include <eagleos/panic.h>
#include <eagleos/pipe.h>
#include <eagleos/pmm.h>
#include <eagleos/rtc.h>
#include <eagleos/sched.h>
#include <eagleos/smp.h>
#include <eagleos/serial.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#include <stdint.h>
#include <stddef.h>

#define INPUT_CAPACITY 192
#define VERSION_STRING "0.22.0"

static void out_write_n(const char *s, size_t len)
{
    if (s == NULL || len == 0U) { return; }
    if (sched_current_is_user()) {
        struct vfs_fd_table *tbl = sched_current_fd_table();
        if (tbl != NULL && vfs_write(tbl, 1, s, len) >= 0) {
            return;
        }
    }
    console_write_n(s, len);
}

static void out_write(const char *s)
{
    if (s == NULL) { return; }
    out_write_n(s, strlen(s));
}

static void out_putc(char c)
{
    out_write_n(&c, 1U);
}

static void write_u64(uint64_t value)
{
    char rev[24];
    char buf[24];
    size_t used = 0;
    if (value == 0) { out_write_n("0", 1U); return; }
    while (value != 0 && used < sizeof(rev)) {
        rev[used++] = (char)('0' + (value % 10));
        value /= 10;
    }
    for (size_t i = 0U; i < used; i++) { buf[i] = rev[used - 1U - i]; }
    out_write_n(buf, used);
}

static void write_hex64(uint64_t value)
{
    static const char hex[] = "0123456789ABCDEF";
    out_write("0x");
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t nibble = (uint8_t)((value >> shift) & 0xFU);
        if (nibble != 0 || started || shift == 0) {
            out_putc(hex[nibble]);
            started = true;
        }
    }
}

static void write_kib_or_mib(uint64_t bytes)
{
    if (bytes >= 1024ULL * 1024ULL) {
        write_u64(bytes / (1024ULL * 1024ULL));
        out_write(" MiB");
    } else {
        write_u64(bytes / 1024ULL);
        out_write(" KiB");
    }
}

static void write_mib_pages(uint64_t pages)
{
    write_u64((pages * PMM_PAGE_SIZE) / (1024ULL * 1024ULL));
    out_write(" MiB (");
    write_u64(pages);
    out_write(" pages)");
}

static void store_u32_le(char *destination, uint32_t value)
{
    destination[0] = (char)(value & 0xFF);
    destination[1] = (char)((value >> 8) & 0xFF);
    destination[2] = (char)((value >> 16) & 0xFF);
    destination[3] = (char)((value >> 24) & 0xFF);
}

static void cpuid(uint32_t leaf, uint32_t subleaf,
                  uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                      : "a"(leaf), "c"(subleaf) : "memory");
}

static void diag_cpu(void)
{
    uint32_t a, b, c, d;
    char vendor[13];
    cpuid(0, 0, &a, &b, &c, &d);
    store_u32_le(&vendor[0], b);
    store_u32_le(&vendor[4], d);
    store_u32_le(&vendor[8], c);
    vendor[12] = '\0';
    out_write("CPU vendor: "); out_write(vendor); out_putc('\n');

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
        out_write("CPU model:  "); out_write(brand); out_putc('\n');
    }

    cpuid(1, 0, &a, &b, &c, &d);
    out_write("Family/model data: EAX=0x");
    static const char hex[] = "0123456789ABCDEF";
    for (int shift = 28; shift >= 0; shift -= 4) {
        out_putc(hex[(a >> shift) & 0xF]);
    }
    out_putc('\n');

    size_t det = smp_detected_count();
    size_t on  = smp_online_count();
    out_write("SMP cores:  "); write_u64(on); out_putc('/'); write_u64(det);
    out_write(" online  (IPI TLB shootdowns: ");
    write_u64(smp_total_tlb_shootdowns()); out_write(")\n");

    out_write("Scheduler:  ");
    out_write(sched_is_smp_enabled() ? "Parallel SMP (per-CPU runqueues + work-stealing)\n"
                                     : "Single-core BSP mode\n");

    for (size_t i = 0U; i < det; i++) {
        struct smp_cpu_info sci;
        if (!smp_get_cpu_info(i, &sci)) { continue; }
        out_write("  CPU "); write_u64(sci.cpu_index);
        out_write(sci.is_bsp ? " [BSP] " : " [AP ] ");
        out_write(sci.online ? "ONLINE  " : "OFFLINE ");
        out_write("LAPIC="); write_u64(sci.lapic_id);
        out_write(" busy="); write_u64(sci.busy_ticks);
        out_write(" idle="); write_u64(sci.idle_ticks);
        out_write(" sw="); write_u64(sci.ctx_switches);
        out_write(" tlb="); write_u64(sci.tlb_shootdowns);
        out_write(" ipi="); write_u64(sci.ipi_rescheds);
        out_putc('\n');
    }
}

static void diag_memory(void)
{
    if (!pmm_is_initialized()) {
        out_write("Physical memory manager is unavailable.\n");
        return;
    }

    uint64_t total = pmm_total_pages();
    uint64_t free = pmm_free_pages();
    uint64_t used = total - free;

    out_write("Framebuffer:    "); out_write(framebuffer_has_backbuffer() ? "RAM shadow backbuffer (0 VRAM reads)\n" : "direct VRAM\n");
    out_write("PMM page size:  "); write_u64(PMM_PAGE_SIZE);
    out_write(" bytes (O(1) refcounts)\nUsable RAM:     "); write_mib_pages(total);
    out_write("\nCurrently free: "); write_mib_pages(free);
    out_write("\nAllocated now:  "); write_u64(used);
    out_write(" pages ("); write_u64((used * PMM_PAGE_SIZE) / 1024ULL);
    out_write(" KiB)\nDemand faults:  "); write_u64(vmm_demand_fault_count());
    out_write(" pages faulted lazily\n");

    struct pmm_memmap_summary map;
    if (pmm_get_memmap_summary(&map)) {
        out_write("Limine map ("); write_u64(map.region_count);
        out_write(" regions): usable="); write_kib_or_mib(map.usable_bytes);
        out_write(", boot="); write_kib_or_mib(map.bootloader_reclaimable_bytes);
        out_write(", acpi="); write_kib_or_mib(map.acpi_reclaimable_bytes + map.acpi_nvs_bytes);
        out_write(", kernel="); write_kib_or_mib(map.kernel_and_modules_bytes);
        out_write(", fb="); write_kib_or_mib(map.framebuffer_bytes);
        out_write(", rsvd="); write_kib_or_mib(map.reserved_bytes);
        out_putc('\n');
    }

    struct heap_stats hs;
    if (heap_get_stats(&hs)) {
        out_write("Kernel heap:    mapped="); write_u64((uint64_t)hs.mapped_bytes / 1024ULL);
        out_write(" KiB, used="); write_u64((uint64_t)hs.used_bytes);
        out_write(" B, free="); write_u64((uint64_t)hs.free_bytes);
        out_write(" B ("); write_u64((uint64_t)hs.active_allocations);
        out_write(" active)\n");
    }
}

static void diag_heap(void)
{
    struct heap_stats hs;
    if (!heap_get_stats(&hs)) { out_write("Kernel heap is unavailable.\n"); return; }

    out_write("Heap base:    "); write_hex64(vmm_heap_base());
    out_write("\nMapped size:  "); write_u64((uint64_t)hs.mapped_bytes / 1024ULL);
    out_write(" KiB ("); write_u64((uint64_t)hs.mapped_bytes);
    out_write(" bytes)\nUsed payload: "); write_u64((uint64_t)hs.used_bytes);
    out_write(" bytes\nFree payload: "); write_u64((uint64_t)hs.free_bytes);
    out_write(" bytes\nBlocks:       "); write_u64((uint64_t)hs.block_count);
    out_write(" ("); write_u64((uint64_t)hs.active_allocations);
    out_write(" active)\nIntegrity:    ");
    out_write(heap_validate() ? "OK\n" : "FAILED\n");
}

static void diag_ps(void)
{
    if (!sched_is_initialized()) { out_write("Scheduler is unavailable.\n"); return; }
    sched_reap_zombies();

    struct kthread_info *list = (struct kthread_info *)kmalloc(SCHED_MAX_THREADS * sizeof(*list));
    if (list == NULL) { out_write("Out of memory.\n"); return; }
    size_t count = sched_snapshot(list, SCHED_MAX_THREADS);

    out_write("PID  PPID  CPU  RING  STATE     TICKS    SWITCHES  NAME\n");
    for (size_t i = 0; i < count; i++) {
        write_u64(list[i].tid);
        out_write(list[i].tid < 10U ? "    " : "   ");
        write_u64(list[i].ppid);
        out_write(list[i].ppid < 10U ? "     " : "    ");
        write_u64(list[i].last_cpu);
        out_write(list[i].last_cpu < 10U ? "    " : "   ");
        out_write(list[i].is_user ? "R3    " : "R0    ");
        const char *st = kthread_state_name(list[i].state);
        out_write(st);
        size_t pad = (strlen(st) < 10U) ? (10U - strlen(st)) : 1U;
        while (pad-- > 0) { out_putc(' '); }
        write_u64(list[i].ticks);
        out_write("        ");
        write_u64(list[i].switches);
        out_write("         ");
        out_write(list[i].name);
        out_putc('\n');
    }
    kfree(list);
}

static void diag_apic(void)
{
    out_write("Interrupt controller: ");
    out_write(irq_is_apic_mode() ? "APIC (LAPIC + IOAPIC, 8259 PIC masked)\n"
                                     : "Legacy 8259 PIC fallback\n");

    if (lapic_is_initialized()) {
        out_write("Local APIC: ");
        if (lapic_is_x2apic()) { out_write("x2APIC (MSR)"); }
        else { out_write("xAPIC MMIO "); write_hex64(lapic_get_phys_base()); }
        out_write(", BSP ID="); write_u64(lapic_get_id()); out_putc('\n');
        if (timer_using_apic()) {
            out_write("LAPIC timer: "); write_u64(lapic_get_ticks_per_10ms());
            out_write(" ticks per 10 ms (div 16)\n");
        }
    }

    const struct acpi_apic_info *info = acpi_get_apic_info();
    if (info != NULL) {
        out_write("ACPI MADT CPUs: "); write_u64(info->cpu_count);
        out_write("  (SMP online: "); write_u64(smp_online_count());
        out_write(", TLB IPIs: "); write_u64(smp_total_tlb_shootdowns());
        out_write(")\n");
    }

    if (ioapic_is_initialized()) {
        size_t count = ioapic_get_count();
        for (size_t i = 0; i < count; i++) {
            uint8_t id = 0; uint64_t phys = 0; uint32_t gsi_base = 0; uint32_t pins = 0;
            if (ioapic_get_details(i, &id, &phys, &gsi_base, &pins)) {
                out_write("IOAPIC #"); write_u64(id);
                out_write(": "); write_hex64(phys);
                out_write(" (GSI "); write_u64(gsi_base);
                out_write("-"); write_u64(gsi_base + pins - 1U); out_write(")\n");
            }
        }
    }
}

static void write_hex_pad(uint64_t value, int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; i--) {
        out_putc(hex[(value >> (i * 4)) & 0xFU]);
    }
}

static void diag_pci(void)
{
    size_t count = pci_device_count();
    out_write("PCI bus scan: "); write_u64(count); out_write(" device(s)\n");
    out_write("BDF       VENDOR:DEV  CLASS  DESCRIPTION\n");
    for (size_t i = 0; i < count; i++) {
        const struct pci_device *d = pci_get_device(i);
        if (d == NULL) { continue; }
        write_hex_pad(d->bus, 2); out_putc(':');
        write_hex_pad(d->slot, 2); out_putc('.');
        write_hex_pad(d->func, 1); out_write("  ");
        write_hex_pad(d->vendor_id, 4); out_putc(':');
        write_hex_pad(d->device_id, 4); out_write("   ");
        write_hex_pad(d->class_code, 2); out_putc(':');
        write_hex_pad(d->subclass, 2); out_write("  ");
        out_write(pci_class_name(d->class_code, d->subclass));
        if (d->vendor_id == 0x1AF4U && d->device_id == 0x1001U) {
            out_write(" (VirtIO-blk)");
        }
        out_putc('\n');
    }

    size_t bcount = blkdev_count();
    if (bcount > 0U) {
        out_write("\nBlock devices:\n");
        for (size_t i = 0; i < bcount; i++) {
            struct blkdev *b = blkdev_get(i);
            if (b == NULL) { continue; }
            out_write("  /dev/"); out_write(b->name);
            out_write(": "); write_u64((b->sector_count * b->sector_size) / (1024ULL * 1024ULL));
            out_write(" MiB ("); write_u64(b->sector_count); out_write(" sectors)\n");
        }
    }
}

static void diag_mounts(void)
{
    size_t count = vfs_mount_count();
    out_write("MOUNTPOINT       TYPE     DEVICE\n");
    for (size_t i = 0; i < count; i++) {
        struct vfs_mount_info info;
        if (!vfs_get_mount_info(i, &info)) { continue; }
        out_write(info.path);
        size_t plen = strlen(info.path);
        size_t pad = (plen < 17U) ? (17U - plen) : 1U;
        while (pad-- > 0U) { out_putc(' '); }
        out_write(info.fs_type);
        size_t tlen = strlen(info.fs_type);
        size_t tpad = (tlen < 9U) ? (9U - tlen) : 1U;
        while (tpad-- > 0U) { out_putc(' '); }
        out_write(info.device);
        out_putc('\n');
    }

    size_t bcnt = blkdev_count();
    if (bcnt > 0U) {
        out_write("\nBLOCK DEVICE     SIZE       TYPE\n");
        for (size_t i = 0U; i < bcnt; i++) {
            struct blkdev *b = blkdev_get(i);
            if (b == NULL) { continue; }
            out_write("/dev/");
            out_write(b->name);
            size_t nlen = 5U + strlen(b->name);
            size_t pad = (nlen < 17U) ? (17U - nlen) : 1U;
            while (pad-- > 0U) { out_putc(' '); }
            uint64_t mib = (b->sector_count * (uint64_t)b->sector_size) / (1024ULL * 1024ULL);
            write_u64(mib);
            out_write(" MiB");
            out_write(mib < 10ULL ? "      " : (mib < 100ULL ? "     " : (mib < 1000ULL ? "    " : "   ")));
            out_write(b->is_partition ? "partition\n" : "disk\n");
        }
    }
}

static void diag_version(void)
{
    out_write("EagleOS v" VERSION_STRING " (x86_64");
#ifdef EAGLEOS_DEBUG
    out_write(", debug");
#else
    out_write(", release");
#endif
    out_write(")\n");
}

static void diag_alloc(void)
{
    void *page = pmm_alloc_page();
    if (page == NULL) { out_write("Allocation failed: no free physical pages.\n"); return; }
    bool f1 = pmm_free_page(page);
    bool f2 = !pmm_free_page(page);
    out_write((f1 && f2) ? "Allocated, zeroed, freed (O(1) refcount), and rejected double-free. OK\n"
                             : "Page allocator check failed.\n");
}

struct sched_test_ctx {
    volatile uint64_t spin_loops;
    volatile uint64_t sleeper_steps;
    volatile uint32_t stop_spinner;
};

static void test_spinner_worker(void *arg)
{
    struct sched_test_ctx *ctx = (struct sched_test_ctx *)arg;
    while (__atomic_load_n(&ctx->stop_spinner, __ATOMIC_ACQUIRE) == 0U) {
        __atomic_add_fetch(&ctx->spin_loops, 1ULL, __ATOMIC_RELAXED);
        __asm__ volatile ("pause" ::: "memory");
    }
}

static void test_sleeper_worker(void *arg)
{
    struct sched_test_ctx *ctx = (struct sched_test_ctx *)arg;
    for (int i = 0; i < 4; i++) {
        sched_sleep_ms(30ULL);
        __atomic_add_fetch(&ctx->sleeper_steps, 1ULL, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&ctx->stop_spinner, 1U, __ATOMIC_RELEASE);
}

static void diag_selftest(void)
{
    out_write("Running EagleOS v" VERSION_STRING " self-tests...\n");

    spinlock_t test_lock = SPINLOCK_INIT;
    uint64_t irq_flags = spinlock_irq_save(&test_lock);
    bool locked_ok = spinlock_is_locked(&test_lock) && !spinlock_try_acquire(&test_lock);
    spinlock_irq_restore(&test_lock, irq_flags);
    bool unlocked_ok = !spinlock_is_locked(&test_lock);
    out_write((locked_ok && unlocked_ok) ? "  [PASS] Spinlock acquire/try_acquire/release\n"
                                             : "  [FAIL] Spinlock acquire/try_acquire/release\n");

    bool pmm_ok = false;
    uint64_t pmm_before = pmm_free_pages();
    void *p = pmm_alloc_page();
    if (p != NULL) {
        pmm_ok = pmm_free_page(p) && !pmm_free_page(p) && (pmm_free_pages() == pmm_before);
    }
    out_write(pmm_ok ? "  [PASS] PMM O(1) refcount alloc/ref/free/double-free guard\n"
                         : "  [FAIL] PMM O(1) refcount alloc/ref/free/double-free guard\n");

    struct heap_stats before_hs, after_hs;
    bool heap_ok = heap_get_stats(&before_hs);
    if (heap_ok) {
        uint8_t *a = (uint8_t *)kmalloc(128U);
        uint8_t *b = (uint8_t *)kcalloc(64U, 4U);
        uint8_t *big = (uint8_t *)kmalloc(80U * 1024U);
        if (a == NULL || b == NULL || big == NULL) {
            heap_ok = false;
        } else {
            for (size_t i = 0; i < 256U; i++) { if (b[i] != 0U) { heap_ok = false; } }
            memset(a, 0x5A, 128U);
            memset(big, 0xA5, 80U * 1024U);
            uint8_t *a2 = (uint8_t *)krealloc(a, 512U);
            if (a2 == NULL) { heap_ok = false; kfree(a); }
            else {
                for (size_t i = 0; i < 128U; i++) { if (a2[i] != 0x5AU) { heap_ok = false; } }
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
    out_write(heap_ok ? "  [PASS] Kernel heap alloc/calloc/realloc/expand/coalesce\n"
                          : "  [FAIL] Kernel heap alloc/calloc/realloc/expand/coalesce\n");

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

            uint64_t t1 = 0, t2 = 0, unmapped_phys = 0;
            bool checked = mapped &&
                           vmm_check_user_range(&test_space, va1, 4096U, true) &&
                           !vmm_check_user_range(&test_space, 0xFFFFFFFF80000000ULL, 16U, false) &&
                           vmm_translate(&test_space, va1 + 0x123ULL, &t1) &&
                           vmm_translate(&test_space, va2 + 0x45ULL, &t2) &&
                           t1 == (p1 + 0x123ULL) && t2 == (p2 + 0x45ULL);

            bool unmapped = checked &&
                            vmm_unmap_page_in(&test_space, va1, &unmapped_phys) &&
                            unmapped_phys == p1 && !vmm_translate(&test_space, va1, NULL);

            vmm_ok = unmapped && pmm_free_page(page1) &&
                     vmm_destroy_address_space(&test_space, true) &&
                     (pmm_free_pages() == free_before);
        } else {
            if (page1 != NULL) { (void)pmm_free_page(page1); }
            if (page2 != NULL) { (void)pmm_free_page(page2); }
            (void)vmm_destroy_address_space(&test_space, true);
        }
    }
    out_write(vmm_ok ? "  [PASS] VMM address space & user-range guard (0 leaked pages)\n"
                         : "  [FAIL] VMM address space & user-range guard (0 leaked pages)\n");

    bool sched_ok = false;
    if (sched_is_initialized()) {
        struct heap_stats hs_s0, hs_s1;
        bool got_s0 = heap_get_stats(&hs_s0);
        struct sched_test_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        int t_spin = kthread_create("test-spin", test_spinner_worker, &ctx, true);
        int t_sleep = kthread_create("test-sleep", test_sleeper_worker, &ctx, true);
        if (t_spin > 0 && t_sleep > 0) {
            int j1 = kthread_join(t_sleep);
            int j2 = kthread_join(t_spin);
            bool got_s1 = heap_get_stats(&hs_s1);
            sched_ok = (j1 == 0) && (j2 == 0) && (ctx.sleeper_steps == 4ULL) &&
                       (ctx.spin_loops > 0ULL) && got_s0 && got_s1 &&
                       (hs_s1.active_allocations == hs_s0.active_allocations) &&
                       heap_validate();
        }
    }
    out_write(sched_ok ? "  [PASS] Preemptive scheduler create/preempt/sleep/join\n"
                           : "  [FAIL] Preemptive scheduler create/preempt/sleep/join\n");

    bool vfs_ok = false;
    if (vfs_is_initialized()) {
        struct vfs_fd_table *fds = vfs_kernel_fd_table();
        struct heap_stats hs_v0, hs_v1;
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
            int64_t w2 = vfs_write(fds, fd2, "POSIX!", 6U);
            int64_t sk = vfs_lseek(fds, fd1, 0, VFS_SEEK_SET);
            int ul = vfs_unlink("/", "/.selftest/data.txt");
            char rbuf[16];
            memset(rbuf, 0, sizeof(rbuf));
            int64_t rd = vfs_read(fds, fd2, rbuf, 12U);
            io_ok = (w1 == 6) && (w2 == 6) && (sk == 0) && (ul == 0) &&
                    (rd == 12) && (strcmp(rbuf, "Hello POSIX!") == 0);
        }
        if (fd2 >= 0) { (void)vfs_close(fds, fd2); }
        if (fd1 >= 0) { (void)vfs_close(fds, fd1); }
        int rm_dir = vfs_rmdir("/", "/.selftest");
        bool got_v1 = heap_get_stats(&hs_v1);
        vfs_ok = has_initrd && io_ok && (rm_dir == 0) && got_v0 && got_v1 &&
                 (hs_v1.active_allocations == hs_v0.active_allocations) &&
                 heap_validate();
    }
    out_write(vfs_ok ? "  [PASS] VFS/RAMFS/initramfs POSIX open/dup/lseek/unlink/rmdir\n"
                         : "  [FAIL] VFS/RAMFS/initramfs POSIX open/dup/lseek/unlink/rmdir\n");

    /* 7. VMM CoW clone + write-fault split + Pipe test */
    uint64_t cow_free_before = pmm_free_pages();
    bool cow_ok = false;
    struct vmm_address_space src_sp, dst_sp;
    if (vmm_create_address_space(&src_sp)) {
        void *pg = pmm_alloc_page();
        if (pg != NULL) {
            uint64_t orig_phys = pmm_virt_to_phys(pg);
            uint64_t va = 0x0000000000600000ULL;
            memset(pg, 0x33, VMM_PAGE_SIZE);
            if (vmm_map_page_in(&src_sp, va, orig_phys, VMM_FLAG_WRITABLE | VMM_FLAG_USER) &&
                vmm_clone_address_space_cow(&dst_sp, &src_sp)) {
                bool shared = (pmm_get_refcount(orig_phys) == 2U);
                bool split = shared && vmm_handle_cow_fault(&dst_sp, va);
                uint64_t dst_phys = 0;
                bool distinct = split && vmm_translate(&dst_sp, va, &dst_phys) &&
                                dst_phys != orig_phys &&
                                pmm_get_refcount(orig_phys) == 1U &&
                                (*(uint8_t *)pmm_phys_to_virt(dst_phys) == 0x33U);
                bool d1 = vmm_destroy_address_space(&dst_sp, true);
                bool d2 = vmm_destroy_address_space(&src_sp, true);
                cow_ok = distinct && d1 && d2 && (pmm_free_pages() == cow_free_before);
            } else {
                (void)vmm_destroy_address_space(&src_sp, true);
            }
        } else {
            (void)vmm_destroy_address_space(&src_sp, true);
        }
    }
    out_write(cow_ok ? "  [PASS] VMM Copy-on-Write clone/split/reclaim (0 leaked pages)\n"
                         : "  [FAIL] VMM Copy-on-Write clone/split/reclaim (0 leaked pages)\n");

    bool pipe_ok = false;
    {
        struct vfs_fd_table *fds = vfs_kernel_fd_table();
        int pfds[2] = { -1, -1 };
        if (pipe_create(fds, pfds) == 0) {
            char pbuf[16];
            memset(pbuf, 0, sizeof(pbuf));
            int64_t pw = vfs_write(fds, pfds[1], "PipeOK!", 7U);
            int64_t pr = vfs_read(fds, pfds[0], pbuf, 16U);
            (void)vfs_close(fds, pfds[1]);
            int64_t eof = vfs_read(fds, pfds[0], pbuf, 16U);
            (void)vfs_close(fds, pfds[0]);
            pipe_ok = (pw == 7) && (pr == 7) && (eof == 0) && (strcmp(pbuf, "PipeOK!") == 0);
        }
    }
    out_write(pipe_ok ? "  [PASS] Kernel IPC pipe read/write/EOF\n"
                          : "  [FAIL] Kernel IPC pipe read/write/EOF\n");

    /* 9. /dev + POSIX hardlink test */
    bool dev_link_ok = false;
    {
        struct vfs_fd_table *fds = vfs_kernel_fd_table();
        int nfd = vfs_open(fds, "/", "/dev/null", VFS_O_RDWR, 0);
        int zfd = vfs_open(fds, "/", "/dev/zero", VFS_O_RDONLY, 0);
        bool dev_ok = false;
        if (nfd >= 0 && zfd >= 0) {
            uint8_t zbuf[8];
            memset(zbuf, 0xFF, sizeof(zbuf));
            int64_t nw = vfs_write(fds, nfd, "discard", 7U);
            int64_t nr = vfs_read(fds, nfd, zbuf, 4U);
            int64_t zr = vfs_read(fds, zfd, zbuf, 8U);
            dev_ok = (nw == 7) && (nr == 0) && (zr == 8) && (zbuf[0] == 0U && zbuf[7] == 0U);
        }
        if (nfd >= 0) { (void)vfs_close(fds, nfd); }
        if (zfd >= 0) { (void)vfs_close(fds, zfd); }

        bool ln_ok = false;
        int f1 = vfs_open(fds, "/", "/.hl_a", VFS_O_RDWR | VFS_O_CREAT | VFS_O_TRUNC, 0644U);
        if (f1 >= 0) {
            (void)vfs_write(fds, f1, "HARDLINK", 8U);
            (void)vfs_close(fds, f1);
            int lrc = vfs_link("/", "/.hl_a", "/.hl_b");
            struct vfs_stat s1, s2;
            bool matched = (lrc == 0) &&
                           (vfs_stat("/", "/.hl_a", &s1) == 0) &&
                           (vfs_stat("/", "/.hl_b", &s2) == 0) &&
                           (s1.st_ino == s2.st_ino) && (s1.st_nlink == 2U);
            (void)vfs_unlink("/", "/.hl_a");
            struct vfs_stat s3;
            bool survived = matched && (vfs_stat("/", "/.hl_b", &s3) == 0) && (s3.st_nlink == 1U);
            (void)vfs_unlink("/", "/.hl_b");
            ln_ok = survived;
        }
        dev_link_ok = dev_ok && ln_ok;
    }
    out_write(dev_link_ok ? "  [PASS] VFS /dev/null,/dev/zero & POSIX hardlinks\n"
                              : "  [FAIL] VFS /dev/null,/dev/zero & POSIX hardlinks\n");

    /* 10. v0.12.2 mlibc ABI primitives: RTC, fstat, fcntl/O_CLOEXEC, getdents */
    bool abi_ok = false;
    {
        int64_t rsec = 0, rnsec = 0, msec = 0, mnsec = 0;
        rtc_get_realtime(&rsec, &rnsec);
        rtc_get_monotonic(&msec, &mnsec);
        bool rtc_ok = (rsec >= 1704067200LL) && (rnsec >= 0 && rnsec < 1000000000LL) && (msec >= 0);

        struct vfs_fd_table *fds = vfs_kernel_fd_table();
        int dfd = vfs_open(fds, "/", "/bin", VFS_O_RDONLY | VFS_O_DIRECTORY | VFS_O_CLOEXEC, 0);
        bool fd_ok = false;
        if (dfd >= 0) {
            struct vfs_stat fst;
            struct vfs_dirent ents[4];
            int fflags = vfs_fcntl(fds, dfd, VFS_F_GETFD, 0);
            int dupfd = vfs_fcntl(fds, dfd, VFS_F_DUPFD, 10U);
            int dflags = (dupfd >= 0) ? vfs_fcntl(fds, dupfd, VFS_F_GETFD, 0) : -1;
            int nents = vfs_getdents(fds, dfd, ents, 4U);
            fd_ok = (vfs_fstat(fds, dfd, &fst) == 0) && (fst.st_type == VFS_TYPE_DIR) &&
                    (fflags == (int)VFS_FD_CLOEXEC) && (dupfd >= 10) && (dflags == 0) && (nents > 0);
            if (dupfd >= 0) { (void)vfs_close(fds, dupfd); }
            (void)vfs_close(fds, dfd);
        }
        abi_ok = rtc_ok && fd_ok;
    }
    out_write(abi_ok ? "  [PASS] v0.12.2 mlibc ABI (RTC, fstat, fcntl/CLOEXEC, getdents)\n"
                         : "  [FAIL] v0.12.2 mlibc ABI (RTC, fstat, fcntl/CLOEXEC, getdents)\n");

    out_write("Self-test summary: ");
    out_write((locked_ok && unlocked_ok && pmm_ok && heap_ok && vmm_ok && sched_ok && vfs_ok && cow_ok && pipe_ok && dev_link_ok && abi_ok)
                      ? "ALL PASSED\n" : "FAILED\n");
}

__attribute__((noreturn))
static void diag_reboot(void)
{
    console_write("Requesting reboot...\n");
    __asm__ volatile ("cli" ::: "memory");
    uint8_t value;
    __asm__ volatile ("inb $0x64, %0" : "=a"(value));
    for (uint32_t i = 0; i < 100000; i++) { __asm__ volatile ("pause"); }
    __asm__ volatile ("outb %0, $0x64" : : "a"((uint8_t)0xFE) : "memory");
    __asm__ volatile ("outb %0, %1" : : "a"((uint8_t)0x06), "Nd"((uint16_t)0x0CF9) : "memory");
    for (;;) { __asm__ volatile ("hlt"); }
}

__attribute__((noreturn))
static void diag_halt(void)
{
    console_write("EagleOS halted. It is safe to power off the machine.\n");
    __asm__ volatile ("cli" ::: "memory");
    for (;;) { __asm__ volatile ("hlt"); }
}

__attribute__((noreturn))
static void diag_poweroff(void)
{
    console_write("Powering off EagleOS (ACPI S5)...\n");
    (void)acpi_poweroff();
    console_write("ACPI poweroff unavailable; system halted. It is safe to turn off power.\n");
    __asm__ volatile ("cli" ::: "memory");
    for (;;) { __asm__ volatile ("hlt"); }
}


static void print_ipv4_k(uint32_t ip)
{
    write_u64((ip >> 24) & 0xFFU); console_putc('.');
    write_u64((ip >> 16) & 0xFFU); console_putc('.');
    write_u64((ip >> 8) & 0xFFU);  console_putc('.');
    write_u64(ip & 0xFFU);
}

static void print_mac_k(const uint8_t mac[6])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 6U; i++) {
        if (i > 0U) { console_putc(':'); }
        console_putc(hex[(mac[i] >> 4) & 0x0FU]);
        console_putc(hex[mac[i] & 0x0FU]);
    }
}

static void diag_net(void)
{
    size_t n = netdev_count();
    if (n == 0U) {
        console_write("No network interfaces registered.\n");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        struct eagleos_net_info info;
        if (net_get_info((uint32_t)i, &info) != 0) { continue; }
        console_write(info.name);
        console_write(": ");
        console_write((info.flags & EAGLEOS_NET_FLAG_UP) ? "UP" : "DOWN");
        console_write(" mac="); print_mac_k(info.mac);
        console_write(" ip="); print_ipv4_k(info.ip);
        console_write(" gw="); print_ipv4_k(info.gateway);
        console_write(" rx="); write_u64(info.rx_packets);
        console_write(" tx="); write_u64(info.tx_packets);
        console_putc('\n');
    }
    struct arp_entry_info arp[16];
    size_t ac = arp_snapshot(arp, 16U);
    console_write("ARP cache ("); write_u64(ac); console_write(" entries):\n");
    for (size_t i = 0; i < ac; i++) {
        console_write("  ");
        print_ipv4_k(arp[i].ip);
        console_write(" -> ");
        print_mac_k(arp[i].mac);
        console_putc('\n');
    }
}


static void diag_i2c(void)
{
    size_t n = i2c_bus_count();
    out_write("Intel LPSS DesignWare I2C controllers: ");
    write_u64(n);
    out_putc('\n');

    for (size_t i = 0U; i < n; i++) {
        struct i2c_bus_info bi;
        if (!i2c_get_bus_info(i, &bi)) { continue; }
        out_write("  i2c-"); write_u64(bi.bus_index);
        out_write("  PCI ");
        write_hex_pad(bi.pci_bus, 2); out_putc(':');
        write_hex_pad(bi.pci_slot, 2); out_putc('.');
        write_u64(bi.pci_func);
        out_write("  ");
        write_hex_pad(bi.vendor_id, 4); out_putc(':');
        write_hex_pad(bi.device_id, 4);
        out_write("  BAR0=0x"); write_hex_pad(bi.bar0_phys, 8);
        out_write("  COMP=0x"); write_hex_pad(bi.comp_type, 8);
        out_putc('\n');
    }

    struct acpi_i2c_hint hints[ACPI_MAX_I2C_HINTS];
    size_t nh = acpi_get_i2c_hid_hints(hints, ACPI_MAX_I2C_HINTS);
    if (nh > 0U) {
        out_write("ACPI DSDT/SSDT I2C-HID hints: ");
        write_u64(nh);
        out_putc('\n');
        for (size_t i = 0U; i < nh && i < ACPI_MAX_I2C_HINTS; i++) {
            out_write("  hint["); write_u64(i); out_write("]: ");
            out_write(hints[i].device_id);
            out_write(" bus=");
            if (hints[i].bus_hint == 0xFFU) { out_write("any"); }
            else { write_u64(hints[i].bus_hint); }
            out_write(" addr=0x"); write_hex_pad(hints[i].addr, 2);
            out_putc('\n');
        }
    }

    struct i2c_hid_status st;
    if (i2c_hid_get_status(&st)) {
        out_write("I2C-HID Touchpad: ONLINE on i2c-");
        write_u64(st.bus_idx);
        out_write(" addr=0x"); write_hex_pad(st.addr7, 2);
        out_write(" reg=0x"); write_hex_pad(st.hid_desc_reg, 4);
        out_write(" VID:PID=");
        write_hex_pad(st.vendor_id, 4); out_putc(':');
        write_hex_pad(st.product_id, 4);
        out_write("\n  mode=");
        out_write(st.ptp_mode_active ? "Precision Touchpad (multi-touch)" : "Mouse compat");
        out_write("  rdesc="); write_u64(st.report_desc_len);
        out_write("B  max_in="); write_u64(st.max_input_len);
        out_write("B\n  reports_rx="); write_u64(st.reports_rx);
        out_write(" (ptp="); write_u64(st.ptp_reports);
        out_write(" mouse="); write_u64(st.mouse_reports);
        out_write(")  scroll="); write_u64(st.scroll_events);
        out_write("  events="); write_u64(st.events_emitted);
        out_write("  ps2_muted=");
        out_write(mouse_is_ps2_suppressed() ? "yes\n" : "no\n");
        out_write("  irq=GSI "); write_u64(st.irq_gsi);
        out_write(st.irq_level_trig ? " (level, " : " (edge, ");
        out_write(st.irq_active_low ? "active-low)" : "active-high)");
        out_write("  irqs_rx="); write_u64(st.irqs_rx);
        out_write("  xfer_errors="); write_u64(st.xfer_errors);
        out_putc('\n');
        struct touchpad_diag td;
        touchpad_get_diag(&td);
        static const char *const out_names[] = { "none", "click", "rclick", "move", "timeout", "drag", "scroll" };
        const char *oname = (td.last_outcome < 7U) ? out_names[td.last_outcome] : "?";
        out_write("  tp_fsm: phys="); write_u64((uint64_t)td.phys_w_dmm);
        out_putc('x'); write_u64((uint64_t)td.phys_h_dmm);
        out_write("dmm  frames="); write_u64(td.frames_rx);
        out_write("  taps="); write_u64(td.taps_fired);
        out_write("  rej(move="); write_u64(td.taps_rejected_move);
        out_write(",time="); write_u64(td.taps_rejected_time);
        out_write(")  drags="); write_u64(td.drags_started);
        out_write("\n  last_touch: outcome="); out_write(oname);
        out_write("  dur="); write_u64(td.last_dur_ms);
        out_write("ms  max_disp="); write_u64((uint64_t)(td.last_max_dmm < 0 ? 0 : td.last_max_dmm));
        out_write("dmm\n");
        for (uint8_t r = 0U; r < st.ring_count && r < 4U; r++) {
            out_write("  pkt["); write_u64(r); out_write("]:");
            size_t show = (st.ring_lens[r] < 14U) ? st.ring_lens[r] : 14U;
            for (size_t k = 0U; k < show; k++) {
                out_putc(' ');
                write_hex_pad(st.ring_pkts[r][k], 2);
            }
            out_putc('\n');
        }
    } else {
        out_write("I2C-HID Touchpad: not detected (using PS/2 mouse)\n");
    }
}


static void diag_usb(void)
{
    struct xhci_controller_info ci;
    if (!xhci_get_controller_info(&ci)) {
        out_write("USB xHCI controller: not detected (or disabled via noxhci)\n");
        return;
    }

    out_write("USB xHCI Controller: PCI ");
    write_hex_pad(ci.pci_bus, 2); out_putc(':');
    write_hex_pad(ci.pci_slot, 2); out_putc('.');
    write_u64(ci.pci_func);
    out_write("  ");
    write_hex_pad(ci.vendor_id, 4); out_putc(':');
    write_hex_pad(ci.device_id, 4);
    out_write("  BAR0="); write_hex64(ci.bar0_phys);
    out_write("  xHCI v");
    write_hex_pad(ci.hci_version >> 8, 1); out_putc('.');
    write_hex_pad(ci.hci_version & 0xFFU, 2);
    out_putc('\n');

    out_write("  ports="); write_u64(ci.max_ports);
    out_write(" (USB2="); write_u64(ci.usb2_ports);
    out_write(" USB3="); write_u64(ci.usb3_ports);
    out_write(")  ctx="); write_u64(ci.context_size);
    out_write("B  scratch="); write_u64(ci.scratchpad_count);
    out_write("  handoff="); out_write(ci.bios_handoff_done ? "yes" : "n/a");
    out_write("  cmds="); write_u64(ci.cmd_completed);
    out_write("  xfers="); write_u64(ci.xfer_completed);
    out_putc('\n');

    struct usb_hid_summary hs;
    usb_hid_get_summary(&hs);
    out_write("  HID: kbd="); write_u64(hs.kbd_count);
    out_write(" ("); write_u64(hs.kbd_reports); out_write(" rpts)  mouse="); write_u64(hs.mouse_count);
    out_write(" ("); write_u64(hs.mouse_reports); out_write(" rpts)\n");
    struct usb_hub_summary hubs;
    usb_hub_get_summary(&hubs);
    struct usb_hotplug_stats hps;
    usb_hotplug_get_stats(&hps);
    out_write("  Hubs: "); write_u64(hubs.hub_count);
    out_write(" ("); write_u64(hubs.total_ports); out_write(" downstream ports)  Hotplug: ");
    out_write(hps.thread_online ? "active" : "off");
    out_write(" (attach="); write_u64(hps.attach_events);
    out_write(" detach="); write_u64(hps.detach_events); out_write(")\n");
    struct usb_msc_summary ms;
    usb_msc_get_summary(&ms);
    for (uint8_t m = 0U; m < ms.drive_count; m++) {
        const struct usb_msc_drive_info *di = &ms.drives[m];
        uint64_t mib = (di->sectors * (uint64_t)di->block_size) / (1024ULL * 1024ULL);
        out_write("  MSC: /dev/"); out_write(di->blk_name);
        out_write("  "); out_write(di->vendor); out_putc(' '); out_write(di->product);
        out_write("  "); write_u64(mib); out_write(" MiB (rd=");
        write_u64(di->reads); out_write(" wr="); write_u64(di->writes); out_write(" secs)\n");
    }

    size_t ndev = xhci_device_count();
    out_write("Enumerated USB devices: ");
    write_u64(ndev);
    out_putc('\n');

    for (size_t i = 0U; i < ndev; i++) {
        struct usb_device_info d;
        if (!xhci_get_device(i, &d)) { continue; }
        if (d.parent_hub_slot != 0U) {
            out_write("    Hub"); write_u64(d.parent_hub_slot);
            out_write(".P"); write_u64(d.hub_port);
        } else {
            out_write("  Port "); write_u64(d.port_id);
        }
        out_write(" [Slot "); write_u64(d.slot_id);
        out_write("] "); out_write(usb_speed_name(d.speed));
        out_write("  ");
        write_hex_pad(d.vendor_id, 4); out_putc(':');
        write_hex_pad(d.product_id, 4);
        if (d.manufacturer[0] != '\0' || d.product[0] != '\0') {
            out_write("  ");
            if (d.manufacturer[0] != '\0') { out_write(d.manufacturer); out_putc(' '); }
            if (d.product[0] != '\0') { out_write(d.product); }
        }
        out_putc('\n');

        for (uint8_t k = 0U; k < d.iface_count; k++) {
            const struct usb_interface_info *ifc = &d.ifaces[k];
            out_write("    If "); write_u64(ifc->iface_num);
            out_write(": class=0x"); write_hex_pad(ifc->class_code, 2);
            out_write("/0x"); write_hex_pad(ifc->subclass, 2);
            out_write("/0x"); write_hex_pad(ifc->protocol, 2);
            out_write(" ("); out_write(usb_class_name(ifc->class_code));
            out_write(") eps="); write_u64(ifc->num_endpoints);
            out_putc('\n');
        }
    }
}


static void diag_lsblk(void)
{
    size_t bcnt = blkdev_count();
    if (bcnt == 0U) {
        out_write("No block devices detected.\n");
        return;
    }

    size_t mcnt = vfs_mount_count();
    out_write("NAME         SIZE        TYPE       FSTYPE   MOUNTPOINT\n");
    for (size_t i = 0U; i < bcnt; i++) {
        struct blkdev *b = blkdev_get(i);
        if (b == NULL) { continue; }

        char devpath[32];
        strlcpy(devpath, "/dev/", sizeof(devpath));
        strlcpy(devpath + 5, b->name, sizeof(devpath) - 5U);

        const char *fstype = "-";
        const char *mp = "";
        struct vfs_mount_info mi;
        for (size_t m = 0U; m < mcnt; m++) {
            if (vfs_get_mount_info(m, &mi) && strcmp(mi.device, devpath) == 0) {
                fstype = mi.fs_type;
                mp = mi.path;
                break;
            }
        }

        if (b->is_partition) { out_write("  "); }
        out_write(b->name);
        size_t nlen = strlen(b->name) + (b->is_partition ? 2U : 0U);
        size_t pad = (nlen < 13U) ? (13U - nlen) : 1U;
        while (pad-- > 0U) { out_putc(' '); }

        uint64_t mib = (b->sector_count * (uint64_t)b->sector_size) / (1024ULL * 1024ULL);
        write_u64(mib);
        out_write(" MiB");
        size_t mlen = 4U;
        uint64_t tmp = mib;
        do { mlen++; tmp /= 10ULL; } while (tmp > 0ULL);
        size_t mpad = (mlen < 12U) ? (12U - mlen) : 1U;
        while (mpad-- > 0U) { out_putc(' '); }

        const char *kind = b->is_partition ? "part" : "disk";
        out_write(kind);
        size_t kpad = (strlen(kind) < 11U) ? (11U - strlen(kind)) : 1U;
        while (kpad-- > 0U) { out_putc(' '); }

        out_write(fstype);
        size_t fpad = (strlen(fstype) < 9U) ? (9U - strlen(fstype)) : 1U;
        while (fpad-- > 0U) { out_putc(' '); }

        out_write(mp);
        out_putc('\n');
    }
}


static void diag_audio(void)
{
    struct hda_diag_info d;
    if (!hda_get_diag(&d)) {
        out_write("Intel HDA Audio: not detected (or disabled via noaudio)\n");
        return;
    }

    static const char *const route_names[4] = { "Auto", "Speakers", "Headphones", "Both" };
    const char *rname = (d.pub.route_mode < 4U) ? route_names[d.pub.route_mode] : "Auto";

    out_write("Intel HDA Controller: PCI ");
    write_hex_pad(d.pci_bus, 2); out_putc(':');
    write_hex_pad(d.pci_slot, 2); out_putc('.');
    write_u64(d.pci_func);
    out_write("  ");
    write_hex_pad(d.pub.pci_id >> 16, 4); out_putc(':');
    write_hex_pad(d.pub.pci_id & 0xFFFFU, 4);
    out_write("  BAR0="); write_hex64(d.bar0_phys);
    out_write("  ISS="); write_u64(d.iss);
    out_write(" OSS="); write_u64(d.oss);
    out_putc('\n');

    out_write("  Codec #"); write_u64(d.pub.codec_addr);
    out_write(": VID="); write_hex64(d.pub.codec_vendor);
    out_write("  AFG=0x"); write_hex_pad(d.afg_nid, 2);
    out_write("  Spk=0x"); write_hex_pad(d.pub.spk_pin, 2);
    out_write("(DAC 0x"); write_hex_pad(d.spk_dac, 2); out_write(")");
    out_write("  HP=0x"); write_hex_pad(d.pub.hp_pin, 2);
    out_write("(DAC 0x"); write_hex_pad(d.hp_dac, 2); out_write(")\n");

    out_write("  Format: 48000 Hz 16-bit Stereo (/dev/audio)  AmpSteps=");
    write_u64(d.dac_nsteps);
    out_write("  Vol="); write_u64(d.pub.volume); out_write("%");
    if (d.pub.muted) { out_write(" [MUTED]"); }
    out_write("  Route="); out_write(rname);
    if (d.pub.hp_pin != 0U) {
        out_write("  HPJack="); out_write(d.pub.hp_plugged ? "plugged" : "unplugged");
    }
    out_putc('\n');

    out_write("  Stream: LPIB="); write_u64(d.lpib);
    out_write("  queued="); write_u64(d.ring_queued);
    out_write(" B  played="); write_u64(d.pub.bytes_written);
    out_write(" B\n");
}

static void diag_power(void)
{
    struct acpi_power_info pi;
    acpi_get_power_info(&pi);
    out_write("ACPI Power Telemetry:\n");
    out_write("  PM Profile:     "); out_write(acpi_pm_profile_name(pi.pm_profile));
    out_write(" ("); write_u64(pi.pm_profile); out_write(")\n");
    out_write("  AC Online:      "); out_write(pi.ac_online ? "yes\n" : "no\n");
    out_write("  Battery AML:    "); out_write(pi.battery_present ? "detected (PNP0C0A)\n" : "none (AC-only)\n");
    out_write("  Battery Charge: ");
    if (pi.battery_pct < 0) {
        out_write(pi.battery_present ? "unknown (AML unavailable)\n" : "N/A\n");
    } else {
        write_u64((uint64_t)pi.battery_pct); out_write("% (");
        if (pi.battery_critical) { out_write("critical"); }
        else if (pi.battery_charging) { out_write("charging"); }
        else if (pi.battery_discharging) { out_write("discharging"); }
        else { out_write(pi.ac_online ? "full" : "discharging"); }
        out_putc(')');
        if (pi.battery_full_mwh > 0U) {
            out_write("  "); write_u64(pi.battery_rem_mwh);
            out_putc('/'); write_u64(pi.battery_full_mwh);
            out_write(" mWh  "); write_u64(pi.battery_rate_mw);
            out_write(" mW  "); write_u64(pi.battery_voltage_mv);
            out_write(" mV");
        }
        out_putc('\n');
    }
    out_write("  EC / Lid / S5:  EC="); out_write(pi.ec_present ? "yes" : "no");
    if (pi.ec_cmd_port != 0U) {
        static const char hx[] = "0123456789abcdef";
        uint16_t ports[2] = { pi.ec_data_port, pi.ec_cmd_port };
        out_putc('(');
        for (size_t k = 0U; k < 2U; k++) {
            if (k == 1U) { out_putc('/'); }
            out_write("0x");
            if (ports[k] > 0xFFU) {
                out_putc(hx[(ports[k] >> 12) & 0xFU]);
                out_putc(hx[(ports[k] >> 8) & 0xFU]);
            }
            out_putc(hx[(ports[k] >> 4) & 0xFU]);
            out_putc(hx[ports[k] & 0xFU]);
        }
        out_putc(')');
    }
    out_write("  Lid="); out_write(pi.lid_present ? (pi.lid_open ? "open" : "closed") : "no");
    out_write("  S5="); out_write(pi.s5_poweroff ? "ready" : "fallback");
    out_write("  uACPI="); out_write(pi.aml_ready ? "ready\n" : "off\n");
}

static void diag_nvme(void)
{
    size_t cnt = nvme_controller_count();
    if (cnt == 0U) {
        out_write("No PCIe NVMe controllers detected.\n");
        return;
    }
    out_write("PCIe NVMe Controllers ("); write_u64(cnt); out_write("):\n");
    for (size_t i = 0U; i < cnt; i++) {
        struct nvme_ctrl_info ci;
        if (!nvme_get_controller_info(i, &ci)) { continue; }
        out_write("  nvme"); write_u64(i);
        out_write(": PCI "); write_u64(ci.bus); out_write(":"); write_u64(ci.slot); out_write("."); write_u64(ci.func);
        out_write("  v"); write_u64((ci.version >> 16) & 0xFFFFU);
        out_write("."); write_u64((ci.version >> 8) & 0xFFU);
        out_write("  qdepth="); write_u64(ci.io_qdepth);
        out_write("  ns="); write_u64(ci.ns_count);
        out_write("  model='"); out_write(ci.model[0] ? ci.model : "NVMe SSD");
        out_write("'\n");
    }
}

int64_t kernel_sysctl(uint32_t cmd)
{
    switch (cmd) {
        case SYSCTL_REBOOT:   diag_reboot();
        case SYSCTL_HALT:     diag_halt();
        case SYSCTL_POWEROFF: diag_poweroff();
        case SYSCTL_PS:       diag_ps(); return 0;
        case SYSCTL_MEMINFO:  diag_memory(); return 0;
        case SYSCTL_HEAPINFO: diag_heap(); return 0;
        case SYSCTL_APICINFO: diag_apic(); return 0;
        case SYSCTL_CPUINFO:  diag_cpu(); return 0;
        case SYSCTL_SELFTEST: diag_selftest(); return 0;
        case SYSCTL_VERSION:  diag_version(); return 0;
        case SYSCTL_ALLOC:    diag_alloc(); return 0;
        case SYSCTL_PCIINFO:  diag_pci(); return 0;
        case SYSCTL_MOUNTS:   diag_mounts(); return 0;
        case SYSCTL_NETINFO:  diag_net(); return 0;
        case SYSCTL_I2CINFO:  diag_i2c(); return 0;
        case SYSCTL_USBINFO:  diag_usb(); return 0;
        case SYSCTL_LSBLK:    diag_lsblk(); return 0;
        case SYSCTL_AUDIOINFO: diag_audio(); return 0;
        case SYSCTL_POWERINFO: diag_power(); return 0;
        case SYSCTL_NVMEINFO:  diag_nvme(); return 0;
        default:              return -EINVAL;
    }
}

__attribute__((noreturn))
void shell_run(bool keyboard_available)
{
    console_set_keyboard_available(keyboard_available);
    console_write("\n[WARN] /bin/init unavailable; running emergency kernel shell.\n");
    console_write("Commands: help, mem, heap, apic, cpu, ps, selftest, reboot, halt\n\n");

    char input[INPUT_CAPACITY];
    for (;;) {
        console_write("kshell> ");
        size_t len = 0;
        for (;;) {
            char ch = '\0';
            if (console_read(&ch, 1U) <= 0) { continue; }
            if (ch == '\r') { ch = '\n'; }
            if (ch == '\n') { console_putc('\n'); input[len] = '\0'; break; }
            if (ch == '\b') {
                if (len > 0) { len--; console_write("\b \b"); }
                continue;
            }
            if (ch >= 0x20 && ch <= 0x7E && len < INPUT_CAPACITY - 1U) {
                input[len++] = ch;
                console_putc(ch);
            }
        }
        if (strcmp(input, "help") == 0) {
            console_write("kshell: help, mem, heap, apic, cpu, ps, selftest, reboot, halt\n");
        } else if (strcmp(input, "mem") == 0) { diag_memory(); }
        else if (strcmp(input, "heap") == 0) { diag_heap(); }
        else if (strcmp(input, "apic") == 0) { diag_apic(); }
        else if (strcmp(input, "cpu") == 0) { diag_cpu(); }
        else if (strcmp(input, "ps") == 0) { diag_ps(); }
        else if (strcmp(input, "selftest") == 0) { diag_selftest(); }
        else if (strcmp(input, "reboot") == 0) { diag_reboot(); }
        else if (strcmp(input, "halt") == 0) { diag_halt(); }
        else if (strcmp(input, "shutdown") == 0 || strcmp(input, "poweroff") == 0) { diag_poweroff(); }
        else if (input[0] != '\0') {
            console_write("Unknown kshell command: "); console_write(input); console_putc('\n');
        }
    }
}
