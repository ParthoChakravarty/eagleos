.section .text

.extern syscall_dispatch

.global syscall_entry
.type syscall_entry, @function
syscall_entry:
    swapgs
    movq %rsp, %gs:8
    movq %gs:0, %rsp

    pushq %gs:8                 /* user_rsp */
    pushq %rcx                  /* user_rip */
    pushq %r11                  /* user_rflags */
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
    pushq %rax                  /* syscall number */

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
    popq %r11                   /* user RFLAGS */
    popq %rcx                   /* user RIP */

    andq $0x00200CD5, %r11
    orq  $0x00000202, %r11

    movq (%rsp), %rsp

    swapgs
    sysretq

/*
 * void enter_usermode(uint64_t user_rip, uint64_t user_rsp);
 */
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

    pushq $0x1B                 /* GDT_USER_DATA_RPL3 */
    pushq %rsi                  /* user_rsp */
    pushq $0x202                /* RFLAGS: IF=1 */
    pushq $0x23                 /* GDT_USER_CODE_RPL3 */
    pushq %rdi                  /* user_rip */

    movw $0x1B, %ax
    movw %ax, %ds
    movw %ax, %es

    xorq %rax, %rax
    xorq %rdi, %rdi
    xorq %rsi, %rsi

    swapgs
    iretq

/*
 * void fork_child_return(const struct syscall_frame *frame);
 *
 * Restores the exact parent syscall register snapshot with RAX=0 and
 * enters Ring 3 via IRETQ.
 *
 * struct syscall_frame offsets:
 *   0:rax  8:r9  16:r8  24:r10  32:rdx  40:rsi  48:rdi
 *   56:r15 64:r14 72:r13 80:r12 88:rbx  96:rbp
 *   104:r11 (rflags)  112:rcx (rip)  120:user_rsp
 */
.global fork_child_return
.type fork_child_return, @function
fork_child_return:
    cli

    /* Build IRETQ frame on current kernel stack while RDI still holds frame*. */
    movq 120(%rdi), %rax        /* user_rsp */
    pushq $0x1B                 /* SS */
    pushq %rax                  /* RSP */

    movq 104(%rdi), %rax        /* user_rflags */
    andq $0x00200CD5, %rax
    orq  $0x00000202, %rax
    pushq %rax                  /* RFLAGS */

    movq 112(%rdi), %rax        /* user_rip */
    pushq $0x23                 /* CS */
    pushq %rax                  /* RIP */

    /* Restore all user GPRs from frame (child return value RAX = 0). */
    movq 8(%rdi),   %r9
    movq 16(%rdi),  %r8
    movq 24(%rdi),  %r10
    movq 32(%rdi),  %rdx
    movq 40(%rdi),  %rsi
    movq 56(%rdi),  %r15
    movq 64(%rdi),  %r14
    movq 72(%rdi),  %r13
    movq 80(%rdi),  %r12
    movq 88(%rdi),  %rbx
    movq 96(%rdi),  %rbp
    movq 104(%rdi), %r11
    movq 112(%rdi), %rcx

    movw $0x1B, %ax
    movw %ax, %ds
    movw %ax, %es

    movq 48(%rdi),  %rdi
    xorq %rax, %rax

    swapgs
    iretq

/*
 * Enable x86-64 FPU/SSE + FXSAVE/FXRSTOR for Ring 3 processes.
 */
.global fpu_enable_hw
.type fpu_enable_hw, @function
fpu_enable_hw:
    movq %cr0, %rax
    andq $~(1 << 2), %rax       /* Clear CR0.EM */
    orq  $(1 << 1), %rax        /* Set CR0.MP */
    andq $~(1 << 3), %rax       /* Clear CR0.TS */
    movq %rax, %cr0

    movq %cr4, %rax
    orq  $((1 << 9) | (1 << 10)), %rax /* CR4.OSFXSR | CR4.OSXMMEXCPT */
    movq %rax, %cr4

    fninit
    ret

.global fpu_save_state
.type fpu_save_state, @function
fpu_save_state:
    fxsave64 (%rdi)
    ret

.global fpu_restore_state
.type fpu_restore_state, @function
fpu_restore_state:
    fxrstor64 (%rdi)
    ret

.section .note.GNU-stack,"",@progbits
