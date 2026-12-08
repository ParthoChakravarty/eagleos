# Build and validation status

The v0.1.0 kernel source was compiled with GCC in freestanding x86-64 mode.
`make check` completed successfully: the output is an ELF64 x86-64 executable
and the linker reported no unresolved symbols.

The UEFI boot directory was generated and contains `EFI/BOOT/BOOTX64.EFI`,
`limine.conf`, and `boot/kernel.elf`.

A runtime boot test was not performed in the build environment because QEMU,
OVMF firmware, and xorriso were not installed there. Install those tools and
follow the README's QEMU instructions to perform the runtime smoke test.
