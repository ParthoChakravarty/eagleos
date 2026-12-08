.section .text

.global gdt_load
.type gdt_load, @function

/*
 * void gdt_load(const struct gdt_register *gdtr);
 *
 * RDI contains the address of GDTR.
 */
gdt_load:

    /*
     * Load our new GDT.
     */
    lgdt (%rdi)

    /*
     * Reload CS using a far return.
     *
     * Kernel code selector = 0x08.
     */
    pushq $0x08

    leaq 1f(%rip), %rax
    pushq %rax

    lretq

1:
    /*
     * Reload kernel data segments.
     *
     * Kernel data selector = 0x10.
     */
    movw $0x10, %ax

    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss

    /*
     * Clear FS and GS selectors.
     */
    xorw %ax, %ax

    movw %ax, %fs
    movw %ax, %gs

    ret


.section .note.GNU-stack,"",@progbits
