# EagleOS v0.1.1

EagleOS is an experimental, freestanding x86-64 operating-system project. This
release builds on the supplied v0.0.4 kernel and adds an interactive shell,
a basic physical page allocator, a PIT timer, uptime reporting, IRQ-driven PS/2
keyboard input, and serial console input. It is a hobby OS development release, not a general-purpose
replacement for Linux, FreeBSD, Windows, or macOS.

## Current features

- Limine v12.11.3 boot protocol; UEFI x86-64 boot and hybrid BIOS/UEFI ISO recipe.
- 64-bit GDT, TSS, IDT, CPU exception handlers and hardware IRQ stubs.
- 8259 PIC remapping and 100 Hz PIT timer interrupt.
- Limine framebuffer console with a built-in bitmap font and scrolling.
- PS/2 keyboard IRQ1 input with a 255-byte scan-code ring buffer (US QWERTY translation).
- COM1 serial input/output remains available as a fallback when no PS/2 controller is present.
- Physical page-frame allocator initialized from Limine's memory map and HHDM.
- Built-in shell commands: `help`, `about`, `version`, `clear`, `echo`, `cpu`,
  `mem`, `uptime`, `alloc`, `reboot`, and `halt`.

## What is not implemented yet

This is not a complete desktop/server OS. There is no filesystem or block-device
driver, no general-purpose heap allocator, no process/thread scheduler, no user
mode, no system-call ABI, no networking stack, no USB/HID driver, no audio stack,
and no graphical desktop/window manager. USB keyboards are not supported directly; use a PS/2 keyboard in the VM or the
COM1 serial terminal. `reboot` uses the legacy 8042 keyboard controller reset
pulse and may not work on every physical machine. `halt` stops
the CPU; it does not command an ACPI power-off.

## Build on Fedora

Install the normal kernel-development tools and QEMU/UEFI firmware:

```sh
sudo dnf install gcc make binutils qemu-system-x86 edk2-ovmf xorriso
```

The project uses the GCC compiler driver to assemble `.S` files. No host libc is
linked into the kernel.

Build the kernel and prepare a UEFI boot directory:

```sh
make clean
make
make check
```

The UEFI files are placed under `build/esp/`. Boot them in QEMU:

```sh
make run
```

`make run` opens a QEMU graphics window and attaches the COM1 serial console to
the terminal. Click the QEMU window once, then type to use the emulated PS/2
keyboard. You can alternatively type in the terminal running QEMU to use the
COM1 serial shell.

Build a hybrid BIOS/UEFI ISO (requires `xorriso`):

```sh
make iso
```

The ISO is named `build/eagleos-0.1.1.iso`. To boot it using OVMF or SeaBIOS:

```sh
make run-iso
make run-bios
```

If OVMF is installed in a non-standard location:

```sh
make run OVMF_CODE=/path/to/OVMF_CODE.fd
```

## Shell quick start

```text
help
about
version
cpu
mem
uptime
echo Hello from EagleOS
alloc
clear
```

The serial shell is available on COM1 at 115200 baud, 8N1. For QEMU, the Makefile
uses `-serial stdio` so the terminal running `make run` can also accept shell
commands.

## Project layout

```text
boot/                       Limine configuration
include/eagleos/             Kernel interfaces
kernel/arch/x86_64/           GDT, IDT and interrupt entry code
kernel/core/                  Console, exception, IRQ and shell code
kernel/drivers/               Framebuffer, serial, keyboard and PIC drivers
kernel/mm/                    Physical page-frame allocator
kernel/time/                  PIT timer
third_party/limine/           Limine binaries, source and license notices
third_party/limine-protocol/  Limine protocol headers
```

## License

Original EagleOS source code is licensed under the BSD 2-Clause License; see
`LICENSE`. Limine and the Limine protocol are third-party components with their
own license and attribution requirements. Their original notices are retained
under `third_party/limine/`.

## Safety

Do not use the `make run` target on a production system's physical disks. The
included commands build or boot a test image; they do not install EagleOS to a
physical disk. Test first in QEMU. No automatic partitioning or disk-writing
installer is included.
