#include <stdint.h>

#include <eagleos/irq.h>
#include <eagleos/idt.h>
#include <eagleos/keyboard.h>
#include <eagleos/mouse.h>
#include <eagleos/i2c_hid.h>
#include <eagleos/lapic.h>
#include <eagleos/pic.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/smp.h>
#include <eagleos/timer.h>

#define DECLARE_IRQ(n) extern void irq##n(void)
DECLARE_IRQ(0);  DECLARE_IRQ(1);  DECLARE_IRQ(2);  DECLARE_IRQ(3);
DECLARE_IRQ(4);  DECLARE_IRQ(5);  DECLARE_IRQ(6);  DECLARE_IRQ(7);
DECLARE_IRQ(8);  DECLARE_IRQ(9);  DECLARE_IRQ(10); DECLARE_IRQ(11);
DECLARE_IRQ(12); DECLARE_IRQ(13); DECLARE_IRQ(14); DECLARE_IRQ(15);
DECLARE_IRQ(16);

extern void ipi_tlb(void);
extern void ipi_resched(void);
extern void ipi_halt(void);
extern void irq_spurious(void);

static void (*const irq_stubs[17])(void) = {
    irq0, irq1, irq2, irq3, irq4, irq5, irq6, irq7,
    irq8, irq9, irq10, irq11, irq12, irq13, irq14, irq15,
    irq16
};

static bool apic_mode = false;

void irq_init(void)
{
    __asm__ volatile ("cli" ::: "memory");

    for (uint8_t i = 0; i < 17; i++) {
        idt_set_gate((uint8_t)(IRQ_VECTOR_BASE + i), irq_stubs[i], 0);
    }

    idt_set_gate((uint8_t)IRQ_IPI_TLB_VECTOR,     ipi_tlb,     0);
    idt_set_gate((uint8_t)IRQ_IPI_RESCHED_VECTOR, ipi_resched, 0);
    idt_set_gate((uint8_t)IRQ_IPI_HALT_VECTOR,    ipi_halt,    0);
    idt_set_gate((uint8_t)LAPIC_SPURIOUS_VECTOR,  irq_spurious, 0);
    idt_load();
}

void irq_set_apic_mode(bool enabled)
{
    apic_mode = enabled;
}

bool irq_is_apic_mode(void)
{
    return apic_mode;
}

void irq_dispatch(uint64_t vector)
{
    if (vector == IRQ_IPI_TLB_VECTOR) {
        smp_handle_tlb_ipi();
        lapic_send_eoi();
        return;
    }
    if (vector == IRQ_IPI_RESCHED_VECTOR) {
        smp_handle_resched_ipi();
        lapic_send_eoi();
        sched_on_resched_ipi();
        return;
    }
    if (vector == IRQ_IPI_HALT_VECTOR) {
        lapic_send_eoi();
        smp_handle_halt_ipi();
    }

    if (vector < 32 || vector > 48) {
        __asm__ volatile ("cli" ::: "memory");
        serial_write("[FATAL] Invalid hardware interrupt vector.\n");
        for (;;) {
            __asm__ volatile ("hlt");
        }
    }

    uint8_t irq = (uint8_t)(vector - 32);
    bool is_timer = (vector == IRQ_TIMER_VECTOR);
    bool is_bsp   = smp_is_bsp();

    if (is_timer) {
        smp_on_timer_tick();
        if (is_bsp) {
            timer_tick();
        }
    } else if (vector == IRQ_KBD_VECTOR) {
        keyboard_handle_irq();
    } else if (vector == IRQ_COM1_VECTOR) {
        serial_handle_irq();
    } else if (vector == IRQ_MOUSE_VECTOR) {
        mouse_handle_irq();
    } else if (vector == IRQ_I2C_HID_VECTOR) {
        i2c_hid_handle_irq();
    } else if (!apic_mode) {
        pic_mask(irq);
    }

    /* Send EOI before preempting so the next thread still receives timer IRQs. */
    if (apic_mode) {
        lapic_send_eoi();
    } else {
        pic_send_eoi(irq);
    }

    if (is_timer) {
        sched_on_tick();
    }
}
