#include <stdint.h>
#include <stddef.h>

#include <limine.h>

#include <eagleos/acpi.h>
#include <eagleos/ahci.h>
#include <eagleos/blkdev.h>
#include <eagleos/console.h>
#include <eagleos/devfs.h>
#include <eagleos/shmfs.h>
#include <eagleos/exception.h>
#include <eagleos/ext2.h>
#include <eagleos/fat32.h>
#include <eagleos/framebuffer.h>
#include <eagleos/gdt.h>
#include <eagleos/heap.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/keyboard.h>
#include <eagleos/mouse.h>
#include <eagleos/i2c.h>
#include <eagleos/i2c_hid.h>
#include <eagleos/part.h>
#include <eagleos/usb.h>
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

#define EAGLEOS_VERSION "0.15.0"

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

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

extern void fpu_enable_hw(void);

static bool boot_verbose = false;
static bool boot_disable_e1000e = false;
static bool boot_disable_i2chid = false;
static bool boot_disable_xhci = false;

static bool cmdline_has_token(const char *cmd, const char *tok)
{
    if (cmd == NULL || tok == NULL) { return false; }
    size_t tlen = strlen(tok);
    const char *p = cmd;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') { p++; }
        const char *start = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') { p++; }
        if ((size_t)(p - start) == tlen && memcmp(start, tok, tlen) == 0) {
            return true;
        }
    }
    return false;
}

static void boot_log(const char *msg)
{
    /* console_write() already echoes to COM1 serial; avoid duplicating lines on serial. */
    if (boot_verbose) {
        console_write(msg);
    } else {
        serial_write(msg);
    }
}

static void draw_boot_header(void)
{
    console_write("\x1b[1;36mEagleOS v" EAGLEOS_VERSION "\x1b[0m ");
    console_write("\x1b[90m— x86-64 POSIX-oriented Unix-like OS\x1b[0m\n");
    console_write("\x1b[90m────────────────────────────────────────────────────────────\x1b[0m\n");
}


static bool try_mount_ext2_range(size_t start_idx, const char *mountpoint)
{
    for (size_t i = start_idx; i < blkdev_count(); i++) {
        struct blkdev *bdev = blkdev_get(i);
        if (bdev == NULL) { continue; }
        struct vfs_node *ext2_root = ext2_mount(bdev);
        if (ext2_root != NULL) {
            char devpath[32];
            strlcpy(devpath, "/dev/", sizeof(devpath));
            strlcpy(devpath + 5, bdev->name, sizeof(devpath) - 5U);
            if (vfs_mount(mountpoint, ext2_root, "ext2", devpath) == 0) {
                boot_log("[OK] Persistent ext2 filesystem mounted at ");
                boot_log(mountpoint);
                boot_log(" (");
                boot_log(devpath);
                boot_log(").\n");
                vfs_node_unref(ext2_root);
                return true;
            }
            vfs_node_unref(ext2_root);
        }
    }
    return false;
}


static bool try_mount_fat32_usb_range(size_t start_idx, const char *mountpoint,
                                      bool skip_eagle_esp, size_t *mounted_idx_out,
                                      size_t skip_idx)
{
    for (size_t i = start_idx; i < blkdev_count(); i++) {
        if (i == skip_idx) { continue; }
        struct blkdev *bdev = blkdev_get(i);
        if (bdev == NULL) { continue; }
        char label[16];
        label[0] = '\0';
        if (!fat32_probe_label(bdev, label, sizeof(label))) { continue; }
        if (skip_eagle_esp && strcmp(label, "EAGLE_ESP") == 0) { continue; }

        struct vfs_node *fat_root = fat32_mount(bdev);
        if (fat_root != NULL) {
            char devpath[32];
            strlcpy(devpath, "/dev/", sizeof(devpath));
            strlcpy(devpath + 5, bdev->name, sizeof(devpath) - 5U);
            if (vfs_mount(mountpoint, fat_root, "fat32", devpath) == 0) {
                boot_log("[OK] FAT32 USB filesystem mounted at ");
                boot_log(mountpoint);
                boot_log(" (");
                boot_log(devpath);
                if (label[0] != '\0') { boot_log(", "); boot_log(label); }
                boot_log(").\n");
                if (mounted_idx_out != NULL) { *mounted_idx_out = i; }
                vfs_node_unref(fat_root);
                return true;
            }
            vfs_node_unref(fat_root);
        }
    }
    return false;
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
    if (cmdline_request.response != NULL && cmdline_request.response->cmdline != NULL) {
        const char *cl = cmdline_request.response->cmdline;
        boot_verbose = cmdline_has_token(cl, "-v") || cmdline_has_token(cl, "verbose");
        boot_disable_e1000e = cmdline_has_token(cl, "noe1000e");
        boot_disable_i2chid = cmdline_has_token(cl, "noi2chid");
        boot_disable_xhci = cmdline_has_token(cl, "noxhci");
    }
    if (boot_verbose) {
        boot_log("[OK] Verbose boot enabled (-v).\n");
    }

    uint64_t hhdm_offset = (hhdm_request.response != NULL) ? hhdm_request.response->offset : 0;

    bool memory_ready = (memory_map_request.response != NULL && hhdm_offset != 0) &&
                        pmm_init(memory_map_request.response, hhdm_offset);
    boot_log(memory_ready ? "[OK] Physical page allocator initialized (O(1) refcounts).\n"
                              : "[WARN] Physical page allocator unavailable.\n");

    bool vmm_ready = memory_ready && vmm_init(hhdm_offset);
    boot_log(vmm_ready ? "[OK] Virtual memory manager initialized.\n"
                           : "[WARN] Virtual memory manager unavailable.\n");

    bool heap_ready = vmm_ready && heap_init();
    boot_log(heap_ready ? "[OK] Kernel heap allocator initialized.\n"
                            : "[WARN] Kernel heap allocator unavailable.\n");

    if (heap_ready && framebuffer_enable_backbuffer()) {
        boot_log("[OK] Framebuffer RAM shadow backbuffer enabled.\n");
    }

    bool vfs_ready = false;
    bool initramfs_loaded = false;
    if (heap_ready) {
        struct vfs_node *root_node = ramfs_create_root();
        if (root_node != NULL && vfs_init(root_node)) {
            vfs_node_unref(root_node);
            vfs_ready = true;
            boot_log("[OK] VFS and writable RAMFS mounted at /.\n");

            if (module_request.response != NULL &&
                module_request.response->module_count > 0 &&
                module_request.response->modules != NULL &&
                module_request.response->modules[0] != NULL) {
                const struct limine_file *mod = module_request.response->modules[0];
                size_t files = 0, dirs = 0;
                if (tarfs_unpack(mod->address, (size_t)mod->size, &files, &dirs)) {
                    initramfs_loaded = true;
                    boot_log("[OK] USTAR initramfs unpacked into RAMFS.\n");
                }
            }

            struct vfs_node *dev_root = devfs_create_root();
            if (dev_root != NULL && vfs_mount("/dev", dev_root, "devfs", "none") == 0) {
                vfs_node_unref(dev_root);
                boot_log("[OK] devfs mounted at /dev (/dev/tty, /dev/fb0, /dev/input/*, /dev/null, /dev/zero).\n");
            }

            struct vfs_node *shm_root = shmfs_create_root();
            if (shm_root != NULL && vfs_mount("/dev/shm", shm_root, "shmfs", "none") == 0) {
                vfs_node_unref(shm_root);
                boot_log("[OK] shmfs mounted at /dev/shm (cross-process zero-copy MAP_SHARED).\n");
            }
        }
    }
    if (!vfs_ready) { boot_log("[WARN] VFS unavailable.\n"); }
    else if (!initramfs_loaded) { boot_log("[WARN] No initramfs module found.\n"); }

    /* PCI bus enumeration + VirtIO-blk + SATA AHCI + persistent ext2 mount at /mnt */
    pci_init();
    blkdev_init();
    net_init();
    boot_log("[OK] PCI bus enumerated.\n");

    bool mounted_mnt_ext2 = false;
    if (memory_ready && heap_ready) {
        if (virtio_blk_init()) {
            boot_log("[OK] VirtIO-blk storage online (/dev/vda).\n");
        }
        if (virtio_net_init()) {
            boot_log("[OK] VirtIO-net interface online (eth0).\n");
        }
        if (boot_disable_e1000e) {
            boot_log("[INFO] Intel e1000e probe skipped (noe1000e).\n");
        } else {
            boot_log("[..] Probing Intel e1000e...\n");
            if (e1000e_init(boot_verbose)) {
                boot_log("[OK] Intel e1000e Ethernet interface online.\n");
            }
        }
        boot_log("[..] Probing SATA AHCI...\n");
        size_t ahci_drives = ahci_init();
        if (ahci_drives > 0U) {
            boot_log("[OK] SATA AHCI storage online (/dev/sda).\n");
        }

        (void)part_scan_all(boot_verbose);
        if (vfs_ready) {
            mounted_mnt_ext2 = try_mount_ext2_range(0U, "/mnt");
        }
    }

    bool sched_ready = heap_ready && sched_init();
    boot_log(sched_ready ? "[OK] Preemptive scheduler initialized.\n"
                             : "[WARN] Kernel scheduler unavailable.\n");

    boot_log("[..] Parsing ACPI tables...\n");
    bool acpi_ready = (vmm_ready && rsdp_request.response != NULL &&
                       rsdp_request.response->address != NULL) &&
                      acpi_init(rsdp_request.response->address, hhdm_offset);
    boot_log(acpi_ready ? "[OK] ACPI MADT parsed.\n"
                            : "[WARN] ACPI MADT unavailable.\n");

    bool apic_ready = false;
    if (acpi_ready) {
        const struct acpi_apic_info *apic_info = acpi_get_apic_info();
        if (apic_info != NULL && lapic_init(apic_info->lapic_address) && ioapic_init(apic_info)) {
            irq_set_apic_mode(true);
            if (timer_init(true)) {
                apic_ready = true;
                boot_log("[OK] Local APIC, IOAPIC, and 100 Hz LAPIC timer online.\n");
            } else {
                irq_set_apic_mode(false);
                boot_log("[WARN] LAPIC timer calibration failed; falling back to 8259 PIC.\n");
            }
        }
    }

    if (!apic_ready) {
        irq_set_apic_mode(false);
        (void)timer_init(false);
        boot_log("[OK] Legacy 8259 PIC + 100 Hz PIT timer fallback online.\n");
    }

    (void)rtc_init();
    boot_log("[OK] CMOS RTC wall-clock initialized.\n");

    boot_log("[..] Initializing PS/2 keyboard & mouse...\n");
    bool keyboard_ready = keyboard_init();
    console_set_keyboard_available(keyboard_ready);
    boot_log(keyboard_ready ? "[OK] PS/2 keyboard IRQ1 initialized.\n"
                            : "[WARN] PS/2 keyboard unavailable; serial input remains enabled.\n");
    bool mouse_ready = mouse_init();
    boot_log(mouse_ready ? (mouse_has_scroll_wheel()
                                ? "[OK] PS/2 IntelliMouse IRQ12 online (scroll wheel).\n"
                                : "[OK] PS/2 mouse IRQ12 online.\n")
                         : "[WARN] PS/2 mouse unavailable.\n");

    bool i2c_hid_ready = false;
    if (boot_disable_i2chid) {
        boot_log("[INFO] Intel LPSS I2C-HID probe skipped (noi2chid).\n");
    } else if (memory_ready && heap_ready) {
        boot_log("[..] Probing Intel LPSS I2C & I2C-HID touchpad...\n");
        size_t i2c_buses = i2c_init(boot_verbose);
        if (i2c_buses > 0U) {
            i2c_hid_ready = i2c_hid_init(boot_verbose);
            boot_log(i2c_hid_ready
                         ? "[OK] I2C-HID Precision Touchpad online (native 2-finger scroll).\n"
                         : "[INFO] Intel LPSS I2C online; no I2C-HID touchpad detected.\n");
        }
    }

    bool usb_hid_ready = false;
    if (boot_disable_xhci) {
        boot_log("[INFO] USB xHCI probe skipped (noxhci).\n");
    } else if (memory_ready && heap_ready) {
        boot_log("[..] Probing USB 3.0 xHCI host controller...\n");
        if (xhci_init(boot_verbose)) {
            boot_log("[OK] USB xHCI controller online (run 'usb' to inspect devices).\n");
            size_t hid_cnt = usb_hid_init(boot_verbose);
            if (hid_cnt > 0U) {
                usb_hid_ready = true;
                boot_log("[OK] USB HID keyboard/mouse driver online (Interrupt-IN).\n");
            }
            size_t pre_usb_blk = blkdev_count();
            size_t msc_cnt = usb_msc_init(boot_verbose);
            if (msc_cnt > 0U) {
                boot_log("[OK] USB Mass Storage (BOT/SCSI) online (/dev/usb0).\n");
                (void)part_scan_all(boot_verbose);
                if (vfs_ready) {
                    bool mounted_usb_mp = false;
                    size_t used_fat_idx = (size_t)-1;

                    /* 1. Mount USB ext2 at /mnt (bare-metal single-stick) or /usb */
                    if (!mounted_mnt_ext2) {
                        mounted_mnt_ext2 = try_mount_ext2_range(pre_usb_blk, "/mnt");
                    } else {
                        (void)vfs_mkdir("/", "/usb", 0755U);
                        mounted_usb_mp = try_mount_ext2_range(pre_usb_blk, "/usb");
                    }

                    /* 2. Mount external FAT32 USB drive (prefer non-ESP label first) */
                    const char *fat_mp = mounted_usb_mp ? "/usb2" : "/usb";
                    (void)vfs_mkdir("/", fat_mp, 0755U);
                    bool got_data_fat = try_mount_fat32_usb_range(
                        pre_usb_blk, fat_mp, true, &used_fat_idx, (size_t)-1
                    );
                    if (!got_data_fat) {
                        /* Fall back to mounting EAGLE_ESP at /usb (or /usb2) */
                        got_data_fat = try_mount_fat32_usb_range(
                            pre_usb_blk, fat_mp, false, &used_fat_idx, (size_t)-1
                        );
                    } else {
                        /* Also expose EAGLE_ESP at /esp if present alongside an external FAT32 drive */
                        (void)vfs_mkdir("/", "/esp", 0755U);
                        (void)try_mount_fat32_usb_range(
                            pre_usb_blk, "/esp", false, NULL, used_fat_idx
                        );
                    }
                }
            }
        }
    }

    if (serial_is_present()) {
        serial_enable_irq();
        boot_log("[OK] COM1 serial IRQ4 enabled.\n");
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
            if (i2c_hid_ready) { (void)i2c_hid_start_thread(); }
            if (usb_hid_ready) { (void)usb_hid_start_thread(); }
            boot_log("[OK] Launched Ring 3 ");
            boot_log(pid1_path);
            boot_log(".\n");
            int init_status = 0;
            (void)process_waitpid(init_pid, &init_status, 0U);
            console_write("\n[kernel] PID 1 exited; dropping to emergency kernel shell.\n");
        } else {
            boot_log("[WARN] Could not spawn /bin/eagled or /bin/init; falling back to kernel shell.\n");
        }
    }

    shell_run(keyboard_ready);
}
