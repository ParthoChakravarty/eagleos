#include <eagleos/serial.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/lapic.h>
#include <eagleos/pic.h>
#include <eagleos/console.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>

#include <stdint.h>

#define COM1               0x3F8
#define SERIAL_BUFFER_SIZE 128U
#define SERIAL_TX_TIMEOUT  100000U

static spinlock_t serial_rx_lock = SPINLOCK_INIT;
static spinlock_t serial_tx_lock = SPINLOCK_INIT;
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
    if (rx_head == rx_tail) { return false; }
    *character = rx_buffer[rx_tail];
    rx_tail = (uint8_t)((rx_tail + 1U) % SERIAL_BUFFER_SIZE);
    return true;
}

static bool drain_rx(void)
{
    if (!serial_present) { return false; }
    bool got_any = false;
    for (unsigned int i = 0; i < 64U; i++) {
        uint8_t lsr = inb(COM1 + 5);
        if (lsr == 0xFFU || (lsr & 0x01U) == 0) { break; }
        uint8_t value = inb(COM1);
        if (value == '\r') {
            previous_was_cr = true;
            buffer_push('\n');
            got_any = true;
            continue;
        }
        if (value == '\n') {
            if (previous_was_cr) { previous_was_cr = false; continue; }
            buffer_push('\n');
            got_any = true;
            continue;
        }
        previous_was_cr = false;
        if (value == 0x08U || value == 0x7FU) {
            buffer_push('\b');
            got_any = true;
        } else if (value == '\t' || value == 0x1BU ||
                   (value >= 0x01U && value <= 0x1AU) ||
                   (value >= 0x20U && value <= 0x7EU) ||
                   value >= 0x80U) {
            if (console_handle_sig_char((char)value)) {
                got_any = true;
                continue;
            }
            buffer_push((char)value);
            got_any = true;
        }
    }
    return got_any;
}

void serial_init(void)
{
    spinlock_init(&serial_rx_lock);
    spinlock_init(&serial_tx_lock);
    rx_head = 0;
    rx_tail = 0;
    previous_was_cr = false;
    serial_present = false;

    outb(COM1 + 7, 0x5AU);
    if (inb(COM1 + 7) != 0x5AU) { return; }
    outb(COM1 + 7, 0xA5U);
    if (inb(COM1 + 7) != 0xA5U) { return; }

    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x80);
    outb(COM1 + 0, 0x01);
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);
    outb(COM1 + 2, 0xC7);
    outb(COM1 + 4, 0x0B);

    serial_present = true;
}

bool serial_is_present(void) { return serial_present; }

void serial_enable_irq(void)
{
    if (!serial_present) { return; }
    uint64_t flags = spinlock_irq_save(&serial_rx_lock);
    for (unsigned int i = 0; i < 64U; i++) {
        uint8_t lsr = inb(COM1 + 5);
        if (lsr == 0xFFU || (lsr & 0x01U) == 0) { break; }
        (void)inb(COM1);
    }
    (void)inb(COM1 + 2);
    outb(COM1 + 1, 0x01);
    spinlock_irq_restore(&serial_rx_lock, flags);

    if (irq_is_apic_mode()) {
        (void)ioapic_route_isa_irq(4U, (uint8_t)IRQ_COM1_VECTOR, lapic_get_id());
    } else {
        pic_unmask(4);
    }
}

void serial_handle_irq(void)
{
    if (!serial_present) { return; }
    uint64_t flags = spinlock_irq_save(&serial_rx_lock);
    (void)inb(COM1 + 2);
    bool got_any = drain_rx();
    spinlock_irq_restore(&serial_rx_lock, flags);
    if (got_any) { sched_wake_console(); }
}

static void serial_putc_unlocked(char c)
{
    if (c == '\n') { serial_putc_unlocked('\r'); }
    for (uint32_t i = 0; i < SERIAL_TX_TIMEOUT; i++) {
        uint8_t lsr = inb(COM1 + 5);
        if (lsr == 0xFFU) { return; }
        if ((lsr & 0x20U) != 0) { outb(COM1, (uint8_t)c); return; }
        __asm__ volatile ("pause");
    }
}

void serial_putc(char c)
{
    if (!serial_present) { return; }
    uint64_t flags = spinlock_irq_save(&serial_tx_lock);
    serial_putc_unlocked(c);
    spinlock_irq_restore(&serial_tx_lock, flags);
}

void serial_write(const char *text)
{
    if (!serial_present || text == 0) { return; }
    uint64_t flags = spinlock_irq_save(&serial_tx_lock);
    while (*text != '\0') { serial_putc_unlocked(*text++); }
    spinlock_irq_restore(&serial_tx_lock, flags);
}

void serial_force_unlock(void)
{
    spinlock_init(&serial_tx_lock);
}

bool serial_try_getc(char *character)
{
    if (!serial_present || character == 0) { return false; }
    uint64_t flags = spinlock_irq_save(&serial_rx_lock);
    if (rx_head == rx_tail) { (void)drain_rx(); }
    bool available = buffer_pop(character);
    spinlock_irq_restore(&serial_rx_lock, flags);
    return available;
}

bool serial_has_data(void)
{
    if (!serial_present) { return false; }
    uint64_t flags = spinlock_irq_save(&serial_rx_lock);
    if (rx_head == rx_tail) { (void)drain_rx(); }
    bool avail = (rx_head != rx_tail);
    spinlock_irq_restore(&serial_rx_lock, flags);
    return avail;
}
