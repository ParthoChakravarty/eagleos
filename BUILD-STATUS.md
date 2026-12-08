# Build and validation status — v0.1.1

The v0.1.1 source was rebuilt with GCC in freestanding x86-64 mode. `make check`
completed successfully: the output is an ELF64 x86-64 executable and the linker
reported no unresolved symbols.

Keyboard input now uses IRQ1 and a scan-code ring buffer. The 8042 configuration
enables IRQ1, and the IRQ dispatcher forwards IRQ1 to the keyboard driver rather
than masking it as an unhandled interrupt. This is intended to fix the shell input
problem in QEMU's emulated PS/2 keyboard.

The UEFI boot directory is generated under `build/esp/`. A runtime QEMU boot test
was not performed in this build environment because QEMU, OVMF firmware and
xorriso are not installed here. Test with `make run` on Fedora. If the keyboard
initialization warning appears, use the COM1 serial terminal or configure a PS/2
keyboard; USB HID input is not implemented yet.
