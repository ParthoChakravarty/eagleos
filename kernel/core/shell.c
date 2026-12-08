#include <eagleos/shell.h>
#include <eagleos/acpi.h>
#include <eagleos/console.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/keyboard.h>
#include <eagleos/lapic.h>
#include <eagleos/pmm.h>
#include <eagleos/serial.h>
#include <eagleos/timer.h>

#include <stdint.h>
#include <stddef.h>

#define INPUT_CAPACITY 128
#define VERSION_STRING "0.2.0"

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

static void write_mib(uint64_t pages)
{
    write_u64((pages * PMM_PAGE_SIZE) / (1024ULL * 1024ULL));
    console_write(" MiB");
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

    console_write("Page size:      ");
    write_u64(PMM_PAGE_SIZE);
    console_write(" bytes\nUsable RAM:     ");
    write_mib(total);
    console_write(" (");
    write_u64(total);
    console_write(" pages)\nCurrently free: ");
    write_mib(free);
    console_write("\nAllocated now:  ");
    write_u64(used);
    console_write(" pages (");
    write_u64((used * PMM_PAGE_SIZE) / 1024ULL);
    console_write(" KiB)\n");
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
    console_write("  mem        Show physical memory statistics\n");
    console_write("  uptime     Show time since boot\n");
    console_write("  alloc      Test one physical page allocation\n");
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

static bool string_equals(const char *left, const char *right)
{
    while (*left != '\0' && *right != '\0') {
        if (*left != *right) {
            return false;
        }
        left++;
        right++;
    }
    return *left == '\0' && *right == '\0';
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

    if (string_equals(command, "help")) {
        command_help();
    } else if (string_equals(command, "about")) {
        console_write("EagleOS is an experimental x86-64 operating system.\n");
        console_write("It is an independent hobby project, not FreeBSD or Linux.\n");
        console_write("Built around the Limine boot protocol with VMM and APIC interrupts.\n");
    } else if (string_equals(command, "version") || string_equals(command, "ver")) {
        console_write("EagleOS v" VERSION_STRING " (x86_64)\n");
    } else if (string_equals(command, "clear")) {
        console_clear();
    } else if (string_equals(command, "echo")) {
        console_write(arguments);
        console_putc('\n');
    } else if (string_equals(command, "cpu")) {
        command_cpu();
    } else if (string_equals(command, "apic")) {
        command_apic();
    } else if (string_equals(command, "mem")) {
        command_memory();
    } else if (string_equals(command, "uptime")) {
        command_uptime();
    } else if (string_equals(command, "alloc")) {
        void *page = pmm_alloc_page();
        if (page == NULL) {
            console_write("Allocation failed: no free physical pages.\n");
        } else if (pmm_free_page(page)) {
            console_write("Allocated, zeroed, and released one 4 KiB page. OK\n");
        } else {
            console_write("Page allocated, but release was rejected.\n");
        }
    } else if (string_equals(command, "reboot")) {
        command_reboot();
    } else if (string_equals(command, "halt")) {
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
