#include <stdint.h>

#include <eagleos/irq.h>
#include <eagleos/idt.h>
#include <eagleos/pic.h>
#include <eagleos/serial.h>
#include <eagleos/timer.h>
#include <eagleos/keyboard.h>

#define DECLARE_IRQ(n) extern void irq##n(void)
DECLARE_IRQ(0);  DECLARE_IRQ(1);  DECLARE_IRQ(2);  DECLARE_IRQ(3);
DECLARE_IRQ(4);  DECLARE_IRQ(5);  DECLARE_IRQ(6);  DECLARE_IRQ(7);
DECLARE_IRQ(8);  DECLARE_IRQ(9);  DECLARE_IRQ(10); DECLARE_IRQ(11);
DECLARE_IRQ(12); DECLARE_IRQ(13); DECLARE_IRQ(14); DECLARE_IRQ(15);

static void (*const irq_stubs[16])(void) = {
    irq0, irq1, irq2, irq3, irq4, irq5, irq6, irq7,
    irq8, irq9, irq10, irq11, irq12, irq13, irq14, irq15
};

void irq_init(void)
{
    __asm__ volatile ("cli" ::: "memory");

    for (uint8_t i = 0; i < 16; i++) {
        idt_set_gate((uint8_t)(32 + i), irq_stubs[i], 0);
    }

    idt_load();
}

void irq_dispatch(uint64_t vector)
{
    if (vector < 32 || vector > 47) {
        __asm__ volatile ("cli" ::: "memory");
        serial_write("[FATAL] Invalid hardware interrupt vector.\n");
        for (;;) {
            __asm__ volatile ("hlt");
        }
    }

    uint8_t irq = (uint8_t)(vector - 32);

    if (irq == 0) {
        timer_tick();
    } else if (irq == 1) {
        keyboard_irq_handler();
    } else {
        /* Unhandled lines are disabled so they cannot storm the CPU. */
        pic_mask(irq);
    }

    pic_send_eoi(irq);
}
