.section .text

.extern syscall_dispatch

.global syscall_entry
.type syscall_entry, @function
syscall_entry:
    swapgs
    movq %rsp, %gs:8
    movq %gs:0, %rsp

    pushq %gs:8
    pushq %rcx
    pushq %r11
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    pushq %rdi
    pushq %rsi
    pushq %rdx
    pushq %r10
    pushq %r8
    pushq %r9
    pushq %rax

    cld
    movq %rsp, %rdi
    movq %rsp, %r12
    andq $-16, %rsp

    sti
    call syscall_dispatch
    cli

    movq %r12, %rsp

    addq $8, %rsp
    popq %r9
    popq %r8
    popq %r10
    popq %rdx
    popq %rsi
    popq %rdi
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    popq %r11
    popq %rcx

    andq $0x00200CD5, %r11
    orq  $0x00000202, %r11

    movq (%rsp), %rsp

    swapgs
    sysretq

.global enter_usermode
.type enter_usermode, @function
enter_usermode:
    cli

    xorq %rax, %rax
    xorq %rbx, %rbx
    xorq %rcx, %rcx
    xorq %rdx, %rdx
    xorq %rbp, %rbp
    xorq %r8,  %r8
    xorq %r9,  %r9
    xorq %r10, %r10
    xorq %r11, %r11
    xorq %r12, %r12
    xorq %r13, %r13
    xorq %r14, %r14
    xorq %r15, %r15

    pushq $0x1B
    pushq %rsi
    pushq $0x202
    pushq $0x23
    pushq %rdi

    movw $0x1B, %ax
    movw %ax, %ds
    movw %ax, %es

    xorq %rax, %rax
    xorq %rdi, %rdi
    xorq %rsi, %rsi

    swapgs
    iretq

.section .note.GNU-stack,"",@progbits
