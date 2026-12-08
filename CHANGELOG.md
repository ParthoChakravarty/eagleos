# Changelog

## v0.1.1

- Fixed keyboard input by enabling the 8042 keyboard IRQ (IRQ1).
- Added an IRQ-fed 255-byte scan-code ring buffer.
- Added a keyboard IRQ dispatch path instead of masking IRQ1 as unhandled.
- Kept the serial shell as an input fallback when PS/2 is unavailable.
- Clarified QEMU keyboard/serial input instructions and USB HID limitations.

## v0.1.0

- Initial integrated x86-64 kernel release with Limine boot, framebuffer console,
  GDT/TSS, IDT, exception and IRQ stubs, PIC, PIT timer, physical page allocator,
  serial I/O, PS/2 input and interactive shell.
