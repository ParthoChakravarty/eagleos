# EagleOS v0.2.0

EagleOS is an experimental, freestanding x86-64 operating-system project.
This release upgrades the kernel from legacy 8259 PIC polling to a minimal
4-level virtual memory manager (VMM), ACPI MADT parsing, Local APIC + IOAPIC
interrupt routing, a PIT-calibrated 100 Hz LAPIC timer, and interrupt-driven
PS/2 keyboard and COM1 serial input.

## Current features

- Limine v12.11.3 boot protocol (base revision 6); UEFI x86-64 boot and hybrid BIOS/UEFI ISO recipe.
- 64-bit GDT, TSS, IDT, CPU exception handlers, hardware IRQ stubs, and APIC spurious vector handler.
- Physical page-frame allocator (PMM) and minimal 4-level Virtual Memory Manager (VMM) with MMIO/RO mapping.
- ACPI RSDP -> RSDT/XSDT -> MADT parser for discovering Local APIC, IOAPICs, and ISA IRQ overrides.
- Local APIC (xAPIC MMIO and x2APIC MSR) with a 100 Hz periodic timer calibrated against PIT Channel 2.
- IOAPIC external IRQ routing (PS/2 keyboard IRQ1 -> vector 33, COM1 serial IRQ4 -> vector 36) with 8259 PIC masked permanently (and automatic 8259 PIC fallback if APIC/ACPI is unavailable).
- Limine framebuffer console with a built-in bitmap font and scrolling.
- Interrupt-driven PS/2 keyboard (US QWERTY scan-code translation with AUX mouse filtering) and COM1 serial input.
- Built-in shell commands: `help`, `about`, `version`, `clear`, `echo`, `cpu`, `apic`, `mem`, `uptime`, `alloc`, `reboot`, and `halt`.

## Build on Fedora

Install the normal kernel-development tools and QEMU/UEFI firmware:

```sh
sudo dnf install gcc make binutils qemu-system-x86 edk2-ovmf xorriso
```

Build the kernel and prepare a UEFI boot directory:

```sh
make clean
make
make check
```

Boot in QEMU (UEFI):

```sh
make run
```

Build a hybrid BIOS/UEFI ISO:

```sh
make iso
make run-iso
make run-bios
```

## License

Original EagleOS source code is licensed under the BSD 2-Clause License; see
`LICENSE`. Limine and the Limine protocol are third-party components with their
own license and attribution requirements under `third_party/limine/`.
