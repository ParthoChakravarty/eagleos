.section .text
.global _start
.type _start, @function
_start:
    xorq %rbp, %rbp
    movq %rsp, %rdi
    lea main(%rip), %rsi
    call __mlibc_entry
    ud2

.section .note.GNU-stack,"",@progbits
