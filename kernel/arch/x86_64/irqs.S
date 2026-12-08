.section .text

.extern irq_dispatch

.macro IRQ_STUB number, vector
.global irq\number
.type irq\number, @function
irq\number:
    pushq $0
    pushq $\vector
    jmp irq_common
.endm

/* Hardware IRQs mapped to vectors 32-47. */

IRQ_STUB 0, 32
IRQ_STUB 1, 33
IRQ_STUB 2, 34
IRQ_STUB 3, 35
IRQ_STUB 4, 36
IRQ_STUB 5, 37
IRQ_STUB 6, 38
IRQ_STUB 7, 39
IRQ_STUB 8, 40
IRQ_STUB 9, 41
IRQ_STUB 10, 42
IRQ_STUB 11, 43
IRQ_STUB 12, 44
IRQ_STUB 13, 45
IRQ_STUB 14, 46
IRQ_STUB 15, 47

/*
 * Local APIC spurious interrupt handler (vector 255).
 * Must return without sending EOI.
 */
.global irq_spurious
.type irq_spurious, @function
irq_spurious:
    iretq

/*
 * Common hardware interrupt handler.
 */
.global irq_common
.type irq_common, @function

irq_common:

    /* Save general-purpose registers. */
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    cli
    cld

    /*
     * The IRQ vector is 120 bytes above the
     * saved register frame.
     */
    movq 120(%rsp), %rdi

    /*
     * Preserve the original stack position.
     * R12 is callee-saved by the C ABI.
     */
    movq %rsp, %r12

    /* Align stack for the C function call. */
    andq $-16, %rsp

    call irq_dispatch

    /* Restore the original stack position. */
    movq %r12, %rsp

    /* Restore registers. */
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax

    /* Remove vector and dummy error code. */
    addq $16, %rsp

    /* Resume interrupted execution. */
    iretq

.section .note.GNU-stack,"",@progbits
