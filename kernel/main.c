#include <stdint.h>
#include <stddef.h>

#include <limine.h>

#include <eagleos/framebuffer.h>
#include <eagleos/serial.h>
#include <eagleos/console.h>
#include <eagleos/keyboard.h>
#include <eagleos/exception.h>
#include <eagleos/gdt.h>
#include <eagleos/irq.h>
#include <eagleos/pic.h>
#include <eagleos/pmm.h>
#include <eagleos/timer.h>
#include <eagleos/shell.h>

#define EAGLEOS_VERSION "0.1.0"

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

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

__attribute__((noreturn))
static void halt_forever(void)
{
    __asm__ volatile ("cli" ::: "memory");
    for (;;) {
        __asm__ volatile ("hlt");
    }
}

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
    framebuffer_draw_text(32, 72, "A small operating system for x86-64", 0xA7B8C8, 1);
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
    serial_write("[OK] 8259 PIC remapped; IRQs masked.\n");

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        serial_write("[FAIL] Limine revision unsupported.\n");
        halt_forever();
    }
    serial_write("[OK] Limine protocol accepted.\n");

    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count == 0) {
        serial_write("[FAIL] No framebuffer available.\n");
        halt_forever();
    }

    struct limine_framebuffer *fb =
        framebuffer_request.response->framebuffers[0];

    if (!framebuffer_init(fb)) {
        serial_write("[FAIL] Framebuffer initialization failed.\n");
        halt_forever();
    }
    serial_write("[OK] Framebuffer initialized.\n");

    draw_boot_screen();

    if (!console_init()) {
        serial_write("[FAIL] Console initialization failed.\n");
        halt_forever();
    }

    bool memory_ready = false;
    if (memory_map_request.response != NULL && hhdm_request.response != NULL) {
        memory_ready = pmm_init(
            memory_map_request.response,
            hhdm_request.response->offset
        );
    }

    if (memory_ready) {
        serial_write("[OK] Physical page allocator initialized.\n");
    } else {
        serial_write("[WARN] Physical page allocator unavailable.\n");
    }

    bool keyboard_ready = keyboard_init();
    if (keyboard_ready) {
        serial_write("[OK] PS/2 keyboard initialized.\n");
    } else {
        serial_write("[WARN] PS/2 keyboard unavailable; serial input remains enabled.\n");
    }

    timer_init();
    serial_write("[OK] PIT timer running at 100 Hz.\n");
    serial_write("[OK] EagleOS shell ready.\n");

    console_write("Welcome to EagleOS v" EAGLEOS_VERSION "!\n");
    console_write("GDT, TSS, IDT, exceptions, framebuffer and timer are online.\n");
    if (memory_ready) {
        console_write("Physical page allocator is online.\n");
    }

    shell_run(keyboard_ready);
}
