# Build and validation status

The v0.2.0 kernel source was compiled cleanly with GCC in freestanding x86-64
mode (`-Wall -Wextra -Wshadow -Wconversion`) with zero warnings and zero
unresolved symbols.

The UEFI boot directory under `build/esp/` contains `EFI/BOOT/BOOTX64.EFI`,
`limine.conf`, `EFI/BOOT/limine.conf`, and the compiled `boot/kernel.elf`.
