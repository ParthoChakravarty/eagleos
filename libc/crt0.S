.section .text._start

.extern __eagleos_start

.global _start
.type _start, @function
_start:
    xorq %rbp, %rbp
    movq (%rsp), %rdi               /* argc */
    leaq 8(%rsp), %rsi              /* argv */
    leaq 16(%rsp, %rdi, 8), %rdx    /* envp */

    movq %rdx, %rcx
1:
    cmpq $0, (%rcx)
    leaq 8(%rcx), %rcx
    jne 1b

    andq $-16, %rsp
    call __eagleos_start

2:
    jmp 2b

.section .note.GNU-stack,"",@progbits
