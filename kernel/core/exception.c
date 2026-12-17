#include <stdint.h>
#include <stddef.h>

#include <eagleos/console.h>
#include <eagleos/exception.h>
#include <eagleos/gdt.h>
#include <eagleos/idt.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/vmm.h>

struct exception_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rsi, rdi, rbp, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

#define DECLARE_ISR(n) extern void isr##n(void)
DECLARE_ISR(0);  DECLARE_ISR(1);  DECLARE_ISR(2);  DECLARE_ISR(3);
DECLARE_ISR(4);  DECLARE_ISR(5);  DECLARE_ISR(6);  DECLARE_ISR(7);
DECLARE_ISR(8);  DECLARE_ISR(9);  DECLARE_ISR(10); DECLARE_ISR(11);
DECLARE_ISR(12); DECLARE_ISR(13); DECLARE_ISR(14); DECLARE_ISR(15);
DECLARE_ISR(16); DECLARE_ISR(17); DECLARE_ISR(18); DECLARE_ISR(19);
DECLARE_ISR(20); DECLARE_ISR(21); DECLARE_ISR(22); DECLARE_ISR(23);
DECLARE_ISR(24); DECLARE_ISR(25); DECLARE_ISR(26); DECLARE_ISR(27);
DECLARE_ISR(28); DECLARE_ISR(29); DECLARE_ISR(30); DECLARE_ISR(31);

static void (*const exception_stubs[32])(void) = {
    isr0,  isr1,  isr2,  isr3,  isr4,  isr5,  isr6,  isr7,
    isr8,  isr9,  isr10, isr11, isr12, isr13, isr14, isr15,
    isr16, isr17, isr18, isr19, isr20, isr21, isr22, isr23,
    isr24, isr25, isr26, isr27, isr28, isr29, isr30, isr31
};

static const char *const exception_names[32] = {
    "Divide Error", "Debug", "Non-Maskable Interrupt", "Breakpoint",
    "Overflow", "Bound Range Exceeded", "Invalid Opcode", "Device Not Available",
    "Double Fault", "Reserved", "Invalid TSS", "Segment Not Present",
    "Stack-Segment Fault", "General Protection Fault", "Page Fault", "Reserved",
    "x87 Floating-Point Exception", "Alignment Check", "Machine Check",
    "SIMD Floating-Point Exception", "Virtualization Exception",
    "Control Protection Exception", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Reserved", "VMM Communication Exception", "Security Exception", "Reserved"
};

void exceptions_init(void)
{
    __asm__ volatile ("cli" ::: "memory");
    for (uint8_t i = 0; i < 32; i++) {
        uint8_t ist_index = (i == 8) ? 1 : 0;
        idt_set_gate(i, exception_stubs[i], ist_index);
    }
    idt_load();
}

static void write_hex_both(uint64_t value)
{
    static const char digits[] = "0123456789ABCDEF";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        buf[2 + i] = digits[(value >> (60 - i * 4)) & 0xFU];
    }
    buf[18] = '\0';
    console_write(buf);
}

static void write_u64_both(uint64_t value)
{
    char digits[24];
    size_t used = 0;
    if (value == 0) { console_putc('0'); return; }
    while (value != 0 && used < sizeof(digits)) {
        digits[used++] = (char)('0' + (value % 10ULL));
        value /= 10ULL;
    }
    while (used > 0) { console_putc(digits[--used]); }
}

static int signal_for_vector(uint64_t vector)
{
    switch (vector) {
        case 0:  return 8;
        case 6:  return 4;
        default: return 11;
    }
}

void exception_handler(struct exception_frame *frame)
{
    __asm__ volatile ("cli" ::: "memory");

    uint64_t cr2 = 0;
    if (frame->vector == 14) {
        __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
    }

    /* Ring 3 Page Fault: handle Copy-on-Write and demand-paged anonymous/file VMAs. */
    if ((frame->cs & 3ULL) != 0ULL &&
        frame->vector == 14 &&
        (frame->error_code & 0x4ULL) != 0ULL &&
        sched_is_initialized()) {
        bool is_present = (frame->error_code & 0x1ULL) != 0ULL;
        bool is_write   = (frame->error_code & 0x2ULL) != 0ULL;
        bool is_exec    = (frame->error_code & 0x10ULL) != 0ULL;
        __asm__ volatile ("sti" ::: "memory");
        struct vmm_address_space *space = sched_current_address_space();
        bool resolved = vmm_handle_page_fault(space, cr2, is_present, is_write, is_exec);
        __asm__ volatile ("cli" ::: "memory");
        if (resolved) {
            return; /* Resume user instruction transparently! */
        }
    }

    if ((frame->cs & 3ULL) != 0ULL && sched_is_initialized()) {
        __asm__ volatile ("sti" ::: "memory");

        console_write("\n[proc] PID ");
        write_u64_both(sched_current_tid());
        console_write(" (");
        console_write(sched_current_name());
        console_write(") crashed: ");
        console_write(frame->vector < 32 ? exception_names[frame->vector] : "Unknown Fault");
        console_write(" (RIP=");
        write_hex_both(frame->rip);
        if (frame->vector == 14) {
            console_write(", CR2=");
            write_hex_both(cr2);
        }
        console_write(", err=");
        write_hex_both(frame->error_code);
        console_write(")\n");

        sched_exit_current(128 + signal_for_vector(frame->vector));
    }

    console_force_unlock();

    console_write("\n\n========================================\n");
    console_write("          EagleOS KERNEL FAULT          \n");
    console_write("========================================\n");
    console_write("Exception: ");
    console_write(frame->vector < 32 ? exception_names[frame->vector] : "Unknown Exception");
    console_write("\nVector:     "); write_hex_both(frame->vector);
    console_write("\nError code: "); write_hex_both(frame->error_code);
    console_write("\nRIP:        "); write_hex_both(frame->rip);
    console_write("\nCS:         "); write_hex_both(frame->cs);
    console_write("\nRFLAGS:     "); write_hex_both(frame->rflags);
    console_write("\nIST1 stack: ");
    console_write(gdt_is_ist1_stack((uintptr_t)frame) ? "ACTIVE" : "NOT ACTIVE");
    if (frame->vector == 14) {
        console_write("\nCR2:        ");
        write_hex_both(cr2);
    }
    console_write("\n========================================\nSystem halted.\n");

    for (;;) {
        __asm__ volatile ("cli; hlt" ::: "memory");
    }
}
