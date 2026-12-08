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
IRQ_STUB 16, 48

.global ipi_tlb
.type ipi_tlb, @function
ipi_tlb:
    pushq $0
    pushq $240
    jmp irq_common

.global ipi_resched
.type ipi_resched, @function
ipi_resched:
    pushq $0
    pushq $241
    jmp irq_common

.global ipi_halt
.type ipi_halt, @function
ipi_halt:
    pushq $0
    pushq $242
    jmp irq_common

.global irq_spurious
.type irq_spurious, @function
irq_spurious:
    iretq

.global irq_common
.type irq_common, @function
irq_common:
    testq $3, 24(%rsp)
    jz 1f
    swapgs
1:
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

    movq 120(%rsp), %rdi
    movq %rsp, %r12
    andq $-16, %rsp

    call irq_dispatch

    movq %r12, %rsp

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

    cli
    testq $3, 24(%rsp)
    jz 2f
    swapgs
2:
    addq $16, %rsp
    iretq

.section .note.GNU-stack,"",@progbits
