#include <stdint.h>
#include <stddef.h>

#include <limine.h>

#include <eagleos/acpi.h>
#include <eagleos/console.h>
#include <eagleos/exception.h>
#include <eagleos/framebuffer.h>
#include <eagleos/gdt.h>
#include <eagleos/heap.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/keyboard.h>
#include <eagleos/lapic.h>
#include <eagleos/panic.h>
#include <eagleos/pic.h>
#include <eagleos/pmm.h>
#include <eagleos/ramfs.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/shell.h>
#include <eagleos/tarfs.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#define EAGLEOS_VERSION "0.4.0"

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memory_map_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

static void draw_boot_screen(void)
{
    uint64_t width = framebuffer_get_width();

    framebuffer_clear(0x0B1020);
    framebuffer_fill_rect(0, 0, width, 90, 0x142A3A);

    if (width > 64) {
        framebuffer_fill_rect(32, 105, width - 64, 2, 0x33566A);
    }

    framebuffer_draw_text(32, 25, "EagleOS", 0x64E6BE, 3);
    framebuffer_draw_text(210, 31, "v" EAGLEOS_VERSION, 0xD9E6F2, 2);
    framebuffer_draw_text(32, 72, "A POSIX-oriented operating system for x86-64", 0xA7B8C8, 1);
}

static void print_motd(void)
{
    if (!vfs_is_initialized()) {
        return;
    }

    struct vfs_fd_table *fds = vfs_kernel_fd_table();
    int fd = vfs_open(fds, "/", "/etc/motd", VFS_O_RDONLY, 0);
    if (fd < 0) {
        return;
    }

    char buf[129];
    for (;;) {
        int64_t n = vfs_read(fds, fd, buf, sizeof(buf) - 1U);
        if (n <= 0) {
            break;
        }
        buf[n] = '\0';
        console_write(buf);
    }

    (void)vfs_close(fds, fd);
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

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        PANIC("Limine base revision unsupported");
    }
    serial_write("[OK] Limine protocol accepted.\n");

    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count == 0) {
        PANIC("No framebuffer available");
    }

    struct limine_framebuffer *fb =
        framebuffer_request.response->framebuffers[0];

    if (!framebuffer_init(fb)) {
        PANIC("Framebuffer initialization failed");
    }
    serial_write("[OK] Framebuffer initialized.\n");

    draw_boot_screen();

    if (!console_init()) {
        PANIC("Console initialization failed");
    }

    uint64_t hhdm_offset = (hhdm_request.response != NULL)
                               ? hhdm_request.response->offset
                               : 0;

    bool memory_ready = false;
    if (memory_map_request.response != NULL && hhdm_offset != 0) {
        memory_ready = pmm_init(memory_map_request.response, hhdm_offset);
    }

    if (memory_ready) {
        serial_write("[OK] Physical page allocator initialized.\n");
    } else {
        serial_write("[WARN] Physical page allocator unavailable.\n");
    }

    bool vmm_ready = memory_ready && vmm_init(hhdm_offset);
    if (vmm_ready) {
        serial_write("[OK] Virtual memory manager initialized.\n");
    } else {
        serial_write("[WARN] Virtual memory manager unavailable.\n");
    }

    bool heap_ready = vmm_ready && heap_init();
    if (heap_ready) {
        serial_write("[OK] Kernel heap allocator initialized.\n");
    } else {
        serial_write("[WARN] Kernel heap allocator unavailable.\n");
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
                size_t files = 0;
                size_t dirs = 0;
                if (tarfs_unpack(mod->address, (size_t)mod->size, &files, &dirs)) {
                    initramfs_loaded = true;
                    serial_write("[OK] USTAR initramfs unpacked into RAMFS.\n");
                }
            }
        }
    }
    if (!vfs_ready) {
        serial_write("[WARN] VFS unavailable.\n");
    } else if (!initramfs_loaded) {
        serial_write("[WARN] No initramfs module found; starting with empty RAMFS.\n");
    }

    bool sched_ready = heap_ready && sched_init();
    if (sched_ready) {
        serial_write("[OK] Preemptive kernel scheduler initialized.\n");
    } else {
        serial_write("[WARN] Kernel scheduler unavailable.\n");
    }

    bool acpi_ready = false;
    if (vmm_ready && rsdp_request.response != NULL &&
        rsdp_request.response->address != NULL) {
        acpi_ready = acpi_init(rsdp_request.response->address, hhdm_offset);
    }

    if (acpi_ready) {
        serial_write("[OK] ACPI MADT parsed.\n");
    } else {
        serial_write("[WARN] ACPI MADT unavailable.\n");
    }

    bool apic_ready = false;
    if (acpi_ready) {
        const struct acpi_apic_info *apic_info = acpi_get_apic_info();
        if (apic_info != NULL &&
            lapic_init(apic_info->lapic_address) &&
            ioapic_init(apic_info)) {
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

    bool keyboard_ready = keyboard_init();
    if (keyboard_ready) {
        serial_write("[OK] PS/2 keyboard IRQ1 initialized.\n");
    } else {
        serial_write("[WARN] PS/2 keyboard unavailable; serial input remains enabled.\n");
    }

    if (serial_is_present()) {
        serial_enable_irq();
        serial_write("[OK] COM1 serial IRQ4 enabled.\n");
    }

    __asm__ volatile ("sti" ::: "memory");
    serial_write("[OK] EagleOS shell ready.\n");

    if (initramfs_loaded) {
        print_motd();
    } else {
        console_write("Welcome to EagleOS v" EAGLEOS_VERSION "!\n");
        console_write("Scheduler, VFS, RAMFS, VMM, Heap, and APIC timer are online.\n");
    }

    shell_run(keyboard_ready);
}
