#include <stdint.h>
#include <stddef.h>

#include <eagleos/exception.h>
#include <eagleos/serial.h>
#include <eagleos/gdt.h>
#include <eagleos/idt.h>


/*
 * Register layout created by exceptions.S.
 *
 * Keep this order synchronized with the assembly push order.
 */
struct exception_frame {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rbp;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;

    uint64_t vector;
    uint64_t error_code;

    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
};

/* Assembly exception handler declarations. */

#define DECLARE_ISR(n) extern void isr##n(void)

DECLARE_ISR(0);
DECLARE_ISR(1);
DECLARE_ISR(2);
DECLARE_ISR(3);
DECLARE_ISR(4);
DECLARE_ISR(5);
DECLARE_ISR(6);
DECLARE_ISR(7);
DECLARE_ISR(8);
DECLARE_ISR(9);
DECLARE_ISR(10);
DECLARE_ISR(11);
DECLARE_ISR(12);
DECLARE_ISR(13);
DECLARE_ISR(14);
DECLARE_ISR(15);
DECLARE_ISR(16);
DECLARE_ISR(17);
DECLARE_ISR(18);
DECLARE_ISR(19);
DECLARE_ISR(20);
DECLARE_ISR(21);
DECLARE_ISR(22);
DECLARE_ISR(23);
DECLARE_ISR(24);
DECLARE_ISR(25);
DECLARE_ISR(26);
DECLARE_ISR(27);
DECLARE_ISR(28);
DECLARE_ISR(29);
DECLARE_ISR(30);
DECLARE_ISR(31);

static void (*const exception_stubs[32])(void) = {
    isr0,  isr1,  isr2,  isr3,
    isr4,  isr5,  isr6,  isr7,
    isr8,  isr9,  isr10, isr11,
    isr12, isr13, isr14, isr15,
    isr16, isr17, isr18, isr19,
    isr20, isr21, isr22, isr23,
    isr24, isr25, isr26, isr27,
    isr28, isr29, isr30, isr31
};


/*
 * Human-readable names for CPU exceptions.
 */
static const char *const exception_names[32] = {
    "Divide Error",
    "Debug",
    "Non-Maskable Interrupt",
    "Breakpoint",
    "Overflow",
    "Bound Range Exceeded",
    "Invalid Opcode",
    "Device Not Available",
    "Double Fault",
    "Reserved",
    "Invalid TSS",
    "Segment Not Present",
    "Stack-Segment Fault",
    "General Protection Fault",
    "Page Fault",
    "Reserved",
    "x87 Floating-Point Exception",
    "Alignment Check",
    "Machine Check",
    "SIMD Floating-Point Exception",
    "Virtualization Exception",
    "Control Protection Exception",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "VMM Communication Exception",
    "Security Exception",
    "Reserved"
};



/*
 * Initialize the Interrupt Descriptor Table.
 */
void exceptions_init(void)
{
    __asm__ volatile ("cli" ::: "memory");

    for (uint8_t i = 0; i < 32; i++) {

        /*
         * Double fault uses dedicated IST1.
         */
        uint8_t ist_index = (i == 8) ? 1 : 0;

        idt_set_gate(
            i,
            exception_stubs[i],
            ist_index
        );
    }

    idt_load();
}

/*
 * Print a 64-bit value in hexadecimal over serial.
 */
static void serial_write_hex(uint64_t value)
{
    static const char digits[] = "0123456789ABCDEF";

    serial_write("0x");

    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t digit = (value >> shift) & 0xF;
        serial_putc(digits[digit]);
    }
}


/*
 * Fatal CPU exception handler.
 */
__attribute__((noreturn))
void exception_handler(struct exception_frame *frame)
{
    __asm__ volatile ("cli" ::: "memory");

    serial_write("\n\n");
    serial_write("========================================\n");
    serial_write("          EagleOS KERNEL FAULT          \n");
    serial_write("========================================\n");

    serial_write("Exception: ");

    if (frame->vector < 32) {
        serial_write(exception_names[frame->vector]);
    } else {
        serial_write("Unknown Exception");
    }

    serial_write("\nVector:     ");
    serial_write_hex(frame->vector);

    serial_write("\nError code: ");
    serial_write_hex(frame->error_code);

    serial_write("\nRIP:        ");
    serial_write_hex(frame->rip);

    serial_write("\nCS:         ");
    serial_write_hex(frame->cs);

    serial_write("\nRFLAGS:     ");
    serial_write_hex(frame->rflags);
    
    serial_write("\nIST1 stack: ");

    if (gdt_is_ist1_stack((uintptr_t)frame)) {
        serial_write("ACTIVE");
    } else {
        serial_write("NOT ACTIVE");
    }

    /*
     * CR2 contains the faulting virtual address after a page fault.
     */
    if (frame->vector == 14) {
        uint64_t cr2;

        __asm__ volatile (
            "mov %%cr2, %0"
            : "=r"(cr2)
        );

        serial_write("\nCR2:        ");
        serial_write_hex(cr2);
    }

    serial_write("\n========================================\n");
    serial_write("System halted.\n");

    for (;;) {
        __asm__ volatile ("cli; hlt" ::: "memory");
    }
}
