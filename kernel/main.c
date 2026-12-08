#include <stdint.h>
#include <stddef.h>

#include <limine.h>

#include <eagleos/acpi.h>
#include <eagleos/ahci.h>
#include <eagleos/blkdev.h>
#include <eagleos/console.h>
#include <eagleos/devfs.h>
#include <eagleos/exception.h>
#include <eagleos/ext2.h>
#include <eagleos/framebuffer.h>
#include <eagleos/gdt.h>
#include <eagleos/heap.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/keyboard.h>
#include <eagleos/lapic.h>
#include <eagleos/panic.h>
#include <eagleos/pci.h>
#include <eagleos/pic.h>
#include <eagleos/pmm.h>
#include <eagleos/ramfs.h>
#include <eagleos/rtc.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/shell.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>
#include <eagleos/tarfs.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>
#include <eagleos/net.h>
#include <eagleos/virtio_blk.h>
#include <eagleos/e1000e.h>
#include <eagleos/virtio_net.h>
#include <eagleos/vmm.h>

#define EAGLEOS_VERSION "0.10.0"

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memory_map_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

extern void fpu_enable_hw(void);

static void draw_boot_header(void)
{
    console_write("\x1b[1;36mEagleOS v" EAGLEOS_VERSION "\x1b[0m ");
    console_write("\x1b[90m— x86-64 POSIX-oriented Unix-like OS\x1b[0m\n");
    console_write("\x1b[90m────────────────────────────────────────────────────────────\x1b[0m\n");
}

void kmain(void)
{
    serial_init();
    serial_write("\nEagleOS v" EAGLEOS_VERSION " starting.\n");

    gdt_init();
    serial_write("[OK] GDT and TSS loaded.\n");

    exceptions_init();
    serial_write("[OK] CPU exception handlers installed.\n");

    irq_init();
    serial_write("[OK] Hardware IRQ gates installed.\n");

    pic_init();
    serial_write("[OK] 8259 PIC remapped and masked.\n");

    fpu_enable_hw();
    serial_write("[OK] FPU/SSE (FXSAVE/FXRSTOR) enabled.\n");

    syscall_init();
    serial_write("[OK] SYSCALL/SYSRET and SWAPGS configured.\n");

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        PANIC("Limine base revision unsupported");
    }
    serial_write("[OK] Limine protocol accepted.\n");

    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count == 0) {
        PANIC("No framebuffer available");
    }

    if (!framebuffer_init(framebuffer_request.response->framebuffers[0])) {
        PANIC("Framebuffer initialization failed");
    }
    serial_write("[OK] Framebuffer initialized.\n");

    if (!console_init()) { PANIC("Console initialization failed"); }
    draw_boot_header();

    uint64_t hhdm_offset = (hhdm_request.response != NULL) ? hhdm_request.response->offset : 0;

    bool memory_ready = (memory_map_request.response != NULL && hhdm_offset != 0) &&
                        pmm_init(memory_map_request.response, hhdm_offset);
    serial_write(memory_ready ? "[OK] Physical page allocator initialized (O(1) refcounts).\n"
                              : "[WARN] Physical page allocator unavailable.\n");

    bool vmm_ready = memory_ready && vmm_init(hhdm_offset);
    serial_write(vmm_ready ? "[OK] Virtual memory manager initialized.\n"
                           : "[WARN] Virtual memory manager unavailable.\n");

    bool heap_ready = vmm_ready && heap_init();
    serial_write(heap_ready ? "[OK] Kernel heap allocator initialized.\n"
                            : "[WARN] Kernel heap allocator unavailable.\n");

    if (heap_ready && framebuffer_enable_backbuffer()) {
        serial_write("[OK] Framebuffer RAM shadow backbuffer enabled.\n");
    }

    bool vfs_ready = false;
    bool initramfs_loaded = false;
    if (heap_ready) {
        struct vfs_node *root_node = ramfs_create_root();
        if (root_node != NULL && vfs_init(root_node)) {
            vfs_node_unref(root_node);
            vfs_ready = true;
            serial_write("[OK] VFS and writable RAMFS mounted at /.\n");

            if (module_request.response != NULL &&
                module_request.response->module_count > 0 &&
                module_request.response->modules != NULL &&
                module_request.response->modules[0] != NULL) {
                const struct limine_file *mod = module_request.response->modules[0];
                size_t files = 0, dirs = 0;
                if (tarfs_unpack(mod->address, (size_t)mod->size, &files, &dirs)) {
                    initramfs_loaded = true;
                    serial_write("[OK] USTAR initramfs unpacked into RAMFS.\n");
                }
            }

            struct vfs_node *dev_root = devfs_create_root();
            if (dev_root != NULL && vfs_mount("/dev", dev_root, "devfs", "none") == 0) {
                vfs_node_unref(dev_root);
                serial_write("[OK] devfs mounted at /dev (/dev/tty, /dev/null, /dev/zero).\n");
            }
        }
    }
    if (!vfs_ready) { serial_write("[WARN] VFS unavailable.\n"); }
    else if (!initramfs_loaded) { serial_write("[WARN] No initramfs module found.\n"); }

    /* PCI bus enumeration + VirtIO-blk + SATA AHCI + persistent ext2 mount at /mnt */
    pci_init();
    blkdev_init();
    net_init();
    serial_write("[OK] PCI bus enumerated.\n");

    if (memory_ready && heap_ready) {
        if (virtio_blk_init()) {
            serial_write("[OK] VirtIO-blk storage online (/dev/vda).\n");
        }
        if (virtio_net_init()) {
            serial_write("[OK] VirtIO-net interface online (eth0).\n");
        }
        if (e1000e_init()) {
            serial_write("[OK] Intel e1000e Ethernet interface online.\n");
        }
        size_t ahci_drives = ahci_init();
        if (ahci_drives > 0U) {
            serial_write("[OK] SATA AHCI storage online (/dev/sda).\n");
        }

        bool mounted_ext2 = false;
        if (vfs_ready) {
            for (size_t i = 0; i < blkdev_count(); i++) {
                struct blkdev *bdev = blkdev_get(i);
                if (bdev == NULL) { continue; }
                struct vfs_node *ext2_root = ext2_mount(bdev);
                if (ext2_root != NULL) {
                    char devpath[32];
                    strlcpy(devpath, "/dev/", sizeof(devpath));
                    strlcpy(devpath + 5, bdev->name, sizeof(devpath) - 5U);
                    if (vfs_mount("/mnt", ext2_root, "ext2", devpath) == 0) {
                        serial_write("[OK] Persistent ext2 filesystem mounted at /mnt (");
                        serial_write(devpath);
                        serial_write(").\n");
                        mounted_ext2 = true;
                    }
                    vfs_node_unref(ext2_root);
                    if (mounted_ext2) { break; }
                }
            }
        }
        if (blkdev_count() == 0U) {
            serial_write("[INFO] No VirtIO-blk or SATA AHCI device found (running from RAMFS).\n");
        } else if (!mounted_ext2) {
            serial_write("[WARN] Block device(s) detected, but no valid ext2 superblock found.\n");
        }
    }

    bool sched_ready = heap_ready && sched_init();
    serial_write(sched_ready ? "[OK] Preemptive scheduler initialized.\n"
                             : "[WARN] Kernel scheduler unavailable.\n");

    bool acpi_ready = (vmm_ready && rsdp_request.response != NULL &&
                       rsdp_request.response->address != NULL) &&
                      acpi_init(rsdp_request.response->address, hhdm_offset);
    serial_write(acpi_ready ? "[OK] ACPI MADT parsed.\n"
                            : "[WARN] ACPI MADT unavailable.\n");

    bool apic_ready = false;
    if (acpi_ready) {
        const struct acpi_apic_info *apic_info = acpi_get_apic_info();
        if (apic_info != NULL && lapic_init(apic_info->lapic_address) && ioapic_init(apic_info)) {
            irq_set_apic_mode(true);
            if (timer_init(true)) {
                apic_ready = true;
                serial_write("[OK] Local APIC, IOAPIC, and 100 Hz LAPIC timer online.\n");
            } else {
                irq_set_apic_mode(false);
                serial_write("[WARN] LAPIC timer calibration failed; falling back to 8259 PIC.\n");
            }
        }
    }

    if (!apic_ready) {
        irq_set_apic_mode(false);
        (void)timer_init(false);
        serial_write("[OK] Legacy 8259 PIC + 100 Hz PIT timer fallback online.\n");
    }

    (void)rtc_init();
    serial_write("[OK] CMOS RTC wall-clock initialized.\n");

    bool keyboard_ready = keyboard_init();
    console_set_keyboard_available(keyboard_ready);
    serial_write(keyboard_ready ? "[OK] PS/2 keyboard IRQ1 initialized.\n"
                                : "[WARN] PS/2 keyboard unavailable; serial input remains enabled.\n");

    if (serial_is_present()) {
        serial_enable_irq();
        serial_write("[OK] COM1 serial IRQ4 enabled.\n");
    }

    __asm__ volatile ("sti" ::: "memory");

    if (vfs_ready && sched_ready) {
        const char *pid1_path = "/bin/eagled";
        const char *eagled_argv[] = { "/bin/eagled" };
        int init_pid = process_spawn("/", "/bin/eagled", eagled_argv, 1U, NULL, 0U);
        if (init_pid <= 0) {
            pid1_path = "/bin/init";
            const char *init_argv[] = { "/bin/init" };
            init_pid = process_spawn("/", "/bin/init", init_argv, 1U, NULL, 0U);
        }
        if (init_pid > 0) {
            net_start_rx_thread();
            serial_write("[OK] Launched Ring 3 ");
            serial_write(pid1_path);
            serial_write(".\n");
            int init_status = 0;
            (void)process_waitpid(init_pid, &init_status, 0U);
            console_write("\n[kernel] PID 1 exited; dropping to emergency kernel shell.\n");
        } else {
            serial_write("[WARN] Could not spawn /bin/eagled or /bin/init; falling back to kernel shell.\n");
        }
    }

    shell_run(keyboard_ready);
}
