#include <stdint.h>

#include <eagleos/pic.h>

#define PIC1_COMMAND 0x20
#define PIC1_DATA    0x21

#define PIC2_COMMAND 0xA0
#define PIC2_DATA    0xA1

#define PIC_EOI      0x20

#define PIC1_OFFSET  0x20
#define PIC2_OFFSET  0x28

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile (
        "outb %0, %1"
        :
        : "a"(value), "Nd"(port)
        : "memory"
    );
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;

    __asm__ volatile (
        "inb %1, %0"
        : "=a"(value)
        : "Nd"(port)
        : "memory"
    );

    return value;
}

static inline void io_wait(void)
{
    outb(0x80, 0);
}

/*
 * Initialize and remap both 8259 PICs.
 *
 * Master PIC: IRQ0-IRQ7  -> vectors 32-39
 * Slave PIC:  IRQ8-IRQ15 -> vectors 40-47
 *
 * All interrupts remain masked afterward.
 */
void pic_init(void)
{
    __asm__ volatile ("cli" ::: "memory");

    /* Start initialization sequence. */
    outb(PIC1_COMMAND, 0x11);
    io_wait();

    outb(PIC2_COMMAND, 0x11);
    io_wait();

    /* Set interrupt vector offsets. */
    outb(PIC1_DATA, PIC1_OFFSET);
    io_wait();

    outb(PIC2_DATA, PIC2_OFFSET);
    io_wait();

    /* Configure master/slave cascade. */
    outb(PIC1_DATA, 0x04);
    io_wait();

    outb(PIC2_DATA, 0x02);
    io_wait();

    /* Select 8086 mode. */
    outb(PIC1_DATA, 0x01);
    io_wait();

    outb(PIC2_DATA, 0x01);
    io_wait();

    /* Mask all IRQs until individual drivers enable them. */
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);
}

/* Mask an IRQ. */
void pic_mask(uint8_t irq)
{
    if (irq >= 16) {
        return;
    }

    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;

    uint8_t line = irq % 8;
    uint8_t mask = inb(port);

    mask |= (uint8_t)(1U << line);

    outb(port, mask);
}

/* Unmask an IRQ. */
void pic_unmask(uint8_t irq)
{
    if (irq >= 16) {
        return;
    }

    /* Enable the master cascade when enabling a slave IRQ. */
    if (irq >= 8) {
        pic_unmask(2);
    }

    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;

    uint8_t line = irq % 8;
    uint8_t mask = inb(port);

    mask &= (uint8_t)~(1U << line);

    outb(port, mask);
}

/* Send End Of Interrupt to the appropriate PIC(s). */
void pic_send_eoi(uint8_t irq)
{
    if (irq >= 16) {
        return;
    }

    if (irq >= 8) {
        outb(PIC2_COMMAND, PIC_EOI);
    }

    outb(PIC1_COMMAND, PIC_EOI);
}
