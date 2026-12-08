#include <eagleos/panic.h>
#include <eagleos/console.h>
#include <eagleos/serial.h>
#include <eagleos/smp.h>

#include <stddef.h>
#include <stdint.h>

static volatile uint32_t panic_active = 0U;

static void write_int(int value)
{
    char digits[16];
    size_t used = 0;

    if (value < 0) {
        console_putc('-');
        value = -value;
    }

    if (value == 0) {
        console_putc('0');
        return;
    }

    unsigned int v = (unsigned int)value;
    while (v != 0U && used < sizeof(digits)) {
        digits[used++] = (char)('0' + (v % 10U));
        v /= 10U;
    }

    while (used > 0) {
        console_putc(digits[--used]);
    }
}

__attribute__((noreturn))
void kpanic(const char *file, int line, const char *message)
{
    __asm__ volatile ("cli" ::: "memory");

    if (__atomic_exchange_n(&panic_active, 1U, __ATOMIC_ACQUIRE) != 0U) {
        serial_write("\n[FATAL] Recursive kernel panic. Halting.\n");
        for (;;) {
            __asm__ volatile ("cli; hlt" ::: "memory");
        }
    }

    smp_halt_other_cpus();
    serial_force_unlock();
    console_force_unlock();

    console_write("\n========================================\n");
    console_write("          EagleOS KERNEL PANIC          \n");
    console_write("========================================\n");
    console_write("Reason:   ");
    console_write(message != NULL ? message : "(no message)");
    console_write("\nLocation: ");
    console_write(file != NULL ? file : "(unknown)");
    console_putc(':');
    write_int(line);
    console_write("\n========================================\n");
    console_write("System halted.\n");

    for (;;) {
        __asm__ volatile ("cli; hlt" ::: "memory");
    }
}
