#include <eagleos/serial.h>
#include <stdint.h>

#define COM1 0x3F8

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

void serial_init(void)
{
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x80);
    outb(COM1 + 0, 0x01); /* 115200 baud / 1 = 115200. */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03); /* 8 data bits, no parity, one stop bit. */
    outb(COM1 + 2, 0xC7); /* Enable and clear FIFO. */
    outb(COM1 + 4, 0x0B);
}

void serial_putc(char c)
{
    if (c == '\n') {
        serial_putc('\r');
    }

    while ((inb(COM1 + 5) & 0x20) == 0) {
        __asm__ volatile ("pause");
    }

    outb(COM1, (uint8_t)c);
}

void serial_write(const char *text)
{
    if (text == 0) {
        return;
    }

    while (*text != '\0') {
        serial_putc(*text++);
    }
}

/* Non-blocking receive. CRLF is treated as one newline. */
bool serial_try_getc(char *character)
{
    static bool previous_was_cr = false;

    if (character == 0 || (inb(COM1 + 5) & 0x01) == 0) {
        return false;
    }

    uint8_t value = inb(COM1);

    if (value == '\r') {
        previous_was_cr = true;
        *character = '\n';
        return true;
    }

    if (value == '\n') {
        if (previous_was_cr) {
            previous_was_cr = false;
            return false;
        }
        *character = '\n';
        return true;
    }

    previous_was_cr = false;

    if (value == 0x08 || value == 0x7F) {
        *character = '\b';
        return true;
    }

    if (value >= 0x20 && value <= 0x7E) {
        *character = (char)value;
        return true;
    }

    return false;
}
