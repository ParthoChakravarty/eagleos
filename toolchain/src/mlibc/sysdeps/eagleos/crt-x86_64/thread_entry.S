.section .text
.global __mlibc_thread_entry
.type __mlibc_thread_entry, @function
__mlibc_thread_entry:
    popq %rdi
    popq %rsi
    popq %rdx
    call __mlibc_thread_trampoline
    ud2

.section .note.GNU-stack,"",@progbits
