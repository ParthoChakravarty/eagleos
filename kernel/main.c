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
#include <eagleos/syscall.h>
#include <eagleos/tarfs.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>
#include <eagleos/vmm.h>

#define EAGLEOS_VERSION "0.5.0"

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6);
__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = { .id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0 };
__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memory_map_request = { .id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0 };
__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = { .id = LIMINE_HHDM_REQUEST_ID, .revision = 0 };
__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = { .id = LIMINE_RSDP_REQUEST_ID, .revision = 0 };
__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = { .id = LIMINE_MODULE_REQUEST_ID, .revision = 0 };
__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;
__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

static void draw_boot_screen(void)
{
    uint64_t width = framebuffer_get_width();
    framebuffer_clear(0x0B1020);
    framebuffer_fill_rect(0, 0, width, 90, 0x142A3A);
    if (width > 64) { framebuffer_fill_rect(32, 105, width - 64, 2, 0x33566A); }
    framebuffer_draw_text(32, 25, "EagleOS", 0x64E6BE, 3);
    framebuffer_draw_text(210, 31, "v" EAGLEOS_VERSION, 0xD9E6F2, 2);
    framebuffer_draw_text(32, 72, "A POSIX-oriented operating system for x86-64", 0xA7B8C8, 1);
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
    syscall_init();
    serial_write("[OK] SYSCALL/SYSRET and SWAPGS configured.\n");

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        PANIC("Limine base revision unsupported");
    }
    serial_write("[OK] Limine protocol accepted.\n");

    if (framebuffer_request.response == NULL || framebuffer_request.response->framebuffer_count == 0) {
        PANIC("No framebuffer available");
    }
    if (!framebuffer_init(framebuffer_request.response->framebuffers[0])) {
        PANIC("Framebuffer initialization failed");
    }
    serial_write("[OK] Framebuffer initialized.\n");

    draw_boot_screen();
    if (!console_init()) { PANIC("Console initialization failed"); }

    uint64_t hhdm_offset = (hhdm_request.response != NULL) ? hhdm_request.response->offset : 0;
    bool memory_ready = (memory_map_request.response != NULL && hhdm_offset != 0) &&
                        pmm_init(memory_map_request.response, hhdm_offset);
    serial_write(memory_ready ? "[OK] Physical page allocator initialized (O(1) bitmap).\n"
                              : "[WARN] Physical page allocator unavailable.\n");

    bool vmm_ready = memory_ready && vmm_init(hhdm_offset);
    serial_write(vmm_ready ? "[OK] Virtual memory manager initialized.\n"
                           : "[WARN] Virtual memory manager unavailable.\n");

    bool heap_ready = vmm_ready && heap_init();
    serial_write(heap_ready ? "[OK] Kernel heap allocator initialized.\n"
                            : "[WARN] Kernel heap allocator unavailable.\n");

    bool vfs_ready = false;
    bool initramfs_loaded = false;
    if (heap_ready) {
        struct vfs_node *root_node = ramfs_create_root();
        if (root_node != NULL && vfs_init(root_node)) {
            vfs_node_unref(root_node);
            vfs_ready = true;
            serial_write("[OK] VFS and writable RAMFS mounted at /.\n");
            if (module_request.response != NULL && module_request.response->module_count > 0 &&
                module_request.response->modules != NULL && module_request.response->modules[0] != NULL) {
                const struct limine_file *mod = module_request.response->modules[0];
                size_t files = 0, dirs = 0;
                if (tarfs_unpack(mod->address, (size_t)mod->size, &files, &dirs)) {
                    initramfs_loaded = true;
                    serial_write("[OK] USTAR initramfs unpacked into RAMFS.\n");
                }
            }
        }
    }
    if (!vfs_ready) { serial_write("[WARN] VFS unavailable.\n"); }
    else if (!initramfs_loaded) { serial_write("[WARN] No initramfs module found; starting with empty RAMFS.\n"); }

    bool sched_ready = heap_ready && sched_init();
    serial_write(sched_ready ? "[OK] Preemptive scheduler initialized.\n"
                             : "[WARN] Kernel scheduler unavailable.\n");

    bool acpi_ready = vmm_ready && rsdp_request.response != NULL &&
                      rsdp_request.response->address != NULL &&
                      acpi_init(rsdp_request.response->address, hhdm_offset);
    serial_write(acpi_ready ? "[OK] ACPI MADT parsed.\n" : "[WARN] ACPI MADT unavailable.\n");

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
        const char *init_argv[] = { "/bin/init" };
        int init_pid = process_spawn("/", "/bin/init", init_argv, 1U);
        if (init_pid > 0) {
            serial_write("[OK] Launched Ring 3 /bin/init.\n");
            int init_status = 0;
            (void)process_waitpid(init_pid, &init_status);
            console_write("\n[kernel] /bin/init exited; dropping to emergency kernel shell.\n");
        } else {
            serial_write("[WARN] Could not spawn /bin/init; falling back to kernel shell.\n");
        }
    }

    shell_run(keyboard_ready);
}
