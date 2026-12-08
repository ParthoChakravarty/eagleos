.section .text

.extern kthread_bootstrap

/*
 * void context_switch(uint64_t **old_rsp_ptr, uint64_t *new_rsp);
 *
 * System V AMD64 ABI:
 *   RDI = pointer to previous thread's saved RSP field
 *   RSI = next thread's saved RSP value
 */
.global context_switch
.type context_switch, @function
context_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq %rsp, (%rdi)
    movq %rsi, %rsp

    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

/*
 * Entry trampoline for newly created kernel threads.
 * context_switch pops R12 = entry function, R13 = argument, and returns here
 * with RSP aligned to 16n + 8 (exact System V C function entry alignment).
 */
.global kthread_trampoline
.type kthread_trampoline, @function
kthread_trampoline:
    movq %r12, %rdi
    movq %r13, %rsi
    jmp kthread_bootstrap

.section .note.GNU-stack,"",@progbits
