.section .text

.extern exception_handler

/*
 * Exceptions that do not push an error code.
 */
.macro ISR_NOERR num
.global isr\num
.type isr\num, @function
isr\num:
    pushq $0
    pushq $\num
    jmp isr_common
.endm

/*
 * Exceptions that already push an error code.
 */
.macro ISR_ERR num
.global isr\num
.type isr\num, @function
isr\num:
    pushq $\num
    jmp isr_common
.endm


/* CPU exception handlers: vectors 0-31 */

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7

ISR_ERR   8

ISR_NOERR 9

ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14

ISR_NOERR 15
ISR_NOERR 16

ISR_ERR   17

ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20

ISR_ERR   21

ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28

ISR_ERR   29
ISR_ERR   30

ISR_NOERR 31


/*
 * Common exception handler.
 *
 * The CPU and individual stubs have already placed:
 *   vector, error code, RIP, CS, RFLAGS
 *
 * Save all general-purpose registers before entering C.
 */
.global isr_common
.type isr_common, @function

isr_common:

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

    /*
     * Disable maskable interrupts and clear the direction flag.
     */
    cli
    cld

    /*
     * Pass the saved register frame as the first C argument.
     */
    movq %rsp, %rdi

    /*
     * Align the stack for the x86-64 System V C calling convention.
     */
    andq $-16, %rsp

    call exception_handler

    /*
     * The C handler should never return.
     * Keep a safe fallback here.
     */
1:
    cli
    hlt
    jmp 1b


.section .note.GNU-stack,"",@progbits
