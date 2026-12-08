#include <eagleos/shell.h>
#include <eagleos/acpi.h>
#include <eagleos/console.h>
#include <eagleos/heap.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/keyboard.h>
#include <eagleos/lapic.h>
#include <eagleos/panic.h>
#include <eagleos/pmm.h>
#include <eagleos/serial.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>
#include <eagleos/vmm.h>

#include <stdint.h>
#include <stddef.h>

#define INPUT_CAPACITY 128
#define VERSION_STRING "0.3.0"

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

static void command_selftest(void)
{
    console_write("Running EagleOS v" VERSION_STRING " Phase 2 self-tests...\n");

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
        uint8_t *big = (uint8_t *)kmalloc(80U * 1024U); /* forces heap expansion */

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

            /* Free page1 manually; let destroy_address_space free page2. */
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

    console_write("Self-test summary: ");
    console_write((locked_ok && unlocked_ok && heap_ok && vmm_ok) ? "ALL PASSED\n" : "FAILED\n");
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
    console_write("  help       Show this command list\n");
    console_write("  about      About EagleOS\n");
    console_write("  version    Show release and architecture\n");
    console_write("  clear      Clear the console\n");
    console_write("  echo TEXT  Print TEXT\n");
    console_write("  cpu        Show processor identification\n");
    console_write("  apic       Show APIC and IRQ routing details\n");
    console_write("  mem        Show physical memory, map, and heap stats\n");
    console_write("  heap       Show kernel heap layout and integrity\n");
    console_write("  selftest   Verify spinlocks, VMM, and kernel heap\n");
    console_write("  uptime     Show time since boot\n");
    console_write("  alloc      Test one physical page allocation\n");
    console_write("  panic now  Trigger a test kernel panic\n");
    console_write("  reboot     Request a hardware reset\n");
    console_write("  halt       Stop the processor\n");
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
        console_write("Built around Limine rev 6, 4-level VMM, kernel heap, and APIC.\n");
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
    console_write("eagle> ");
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
            if (irq_is_apic_mode() || timer_get_ticks() >= 2ULL) {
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
