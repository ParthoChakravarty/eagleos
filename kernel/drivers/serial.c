#include <eagleos/serial.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/lapic.h>
#include <eagleos/pic.h>
#include <eagleos/spinlock.h>

#include <stdint.h>

#define COM1               0x3F8
#define SERIAL_BUFFER_SIZE 128U
#define SERIAL_TX_TIMEOUT  100000U

static spinlock_t serial_rx_lock = SPINLOCK_INIT;
static volatile char rx_buffer[SERIAL_BUFFER_SIZE];
static volatile uint8_t rx_head = 0;
static volatile uint8_t rx_tail = 0;
static bool previous_was_cr = false;
static bool serial_present = false;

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

static void buffer_push(char c)
{
    uint8_t next = (uint8_t)((rx_head + 1U) % SERIAL_BUFFER_SIZE);
    if (next != rx_tail) {
        rx_buffer[rx_head] = c;
        rx_head = next;
    }
}

static bool buffer_pop(char *character)
{
    if (rx_head == rx_tail) {
        return false;
    }
    *character = rx_buffer[rx_tail];
    rx_tail = (uint8_t)((rx_tail + 1U) % SERIAL_BUFFER_SIZE);
    return true;
}

static void drain_rx(void)
{
    if (!serial_present) {
        return;
    }

    for (unsigned int i = 0; i < 64U; i++) {
        uint8_t lsr = inb(COM1 + 5);
        if (lsr == 0xFFU || (lsr & 0x01U) == 0) {
            break;
        }

        uint8_t value = inb(COM1);

        if (value == '\r') {
            previous_was_cr = true;
            buffer_push('\n');
            continue;
        }

        if (value == '\n') {
            if (previous_was_cr) {
                previous_was_cr = false;
                continue;
            }
            buffer_push('\n');
            continue;
        }

        previous_was_cr = false;

        if (value == 0x08U || value == 0x7FU) {
            buffer_push('\b');
        } else if (value >= 0x20U && value <= 0x7EU) {
            buffer_push((char)value);
        }
    }
}

void serial_init(void)
{
    spinlock_init(&serial_rx_lock);
    rx_head = 0;
    rx_tail = 0;
    previous_was_cr = false;
    serial_present = false;

    /* Probe 16550A scratch register so machines without COM1 do not hang. */
    outb(COM1 + 7, 0x5AU);
    if (inb(COM1 + 7) != 0x5AU) {
        return;
    }
    outb(COM1 + 7, 0xA5U);
    if (inb(COM1 + 7) != 0xA5U) {
        return;
    }

    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x80);
    outb(COM1 + 0, 0x01); /* 115200 baud / 1 = 115200. */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03); /* 8 data bits, no parity, one stop bit. */
    outb(COM1 + 2, 0xC7); /* Enable and clear FIFO. */
    outb(COM1 + 4, 0x0B); /* DTR, RTS, OUT2 (IRQ enable). */

    serial_present = true;
}

bool serial_is_present(void)
{
    return serial_present;
}

void serial_enable_irq(void)
{
    if (!serial_present) {
        return;
    }

    uint64_t flags = spinlock_irq_save(&serial_rx_lock);

    /* Drain bounded stale bytes before enabling receive interrupts. */
    for (unsigned int i = 0; i < 64U; i++) {
        uint8_t lsr = inb(COM1 + 5);
        if (lsr == 0xFFU || (lsr & 0x01U) == 0) {
            break;
        }
        (void)inb(COM1);
    }
    (void)inb(COM1 + 2);

    outb(COM1 + 1, 0x01); /* Enable Received Data Available interrupt. */
    spinlock_irq_restore(&serial_rx_lock, flags);

    if (irq_is_apic_mode()) {
        (void)ioapic_route_isa_irq(4U, (uint8_t)IRQ_COM1_VECTOR, lapic_get_id());
    } else {
        pic_unmask(4);
    }
}

void serial_handle_irq(void)
{
    if (!serial_present) {
        return;
    }

    uint64_t flags = spinlock_irq_save(&serial_rx_lock);
    (void)inb(COM1 + 2); /* Acknowledge IIR. */
    drain_rx();
    spinlock_irq_restore(&serial_rx_lock, flags);
}

void serial_putc(char c)
{
    if (!serial_present) {
        return;
    }

    if (c == '\n') {
        serial_putc('\r');
    }

    for (uint32_t i = 0; i < SERIAL_TX_TIMEOUT; i++) {
        uint8_t lsr = inb(COM1 + 5);
        if (lsr == 0xFFU) {
            return;
        }
        if ((lsr & 0x20U) != 0) {
            outb(COM1, (uint8_t)c);
            return;
        }
        __asm__ volatile ("pause");
    }
}

void serial_write(const char *text)
{
    if (!serial_present || text == 0) {
        return;
    }

    while (*text != '\0') {
        serial_putc(*text++);
    }
}

/* Non-blocking receive. CRLF is treated as one newline. */
bool serial_try_getc(char *character)
{
    if (!serial_present || character == 0) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&serial_rx_lock);

    if (rx_head == rx_tail) {
        drain_rx();
    }

    bool available = buffer_pop(character);

    spinlock_irq_restore(&serial_rx_lock, flags);
    return available;
}
