# EagleOS v0.3.0

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

v0.3.0 completes **Phase 2 (Core Kernel Infrastructure)** on top of v0.2.0's
ACPI/APIC interrupt stack.

## Features in v0.3.0

- **Synchronization:** SMP-ready atomic TTAS `spinlock_t` with `spinlock_irq_save`/`spinlock_irq_restore` across PMM, VMM, Heap, Keyboard, and Serial.
- **Diagnostics & Panic:** Reusable `kpanic()`, `PANIC()`, and `KASSERT()` macros outputting to both framebuffer and COM1 serial.
- **Full 4-Level VMM:** `vmm_map_page_in()`, `vmm_unmap_page_in()` (with empty table pruning), `vmm_translate()`, `vmm_create_address_space()`, `vmm_destroy_address_space()`, and `vmm_switch_address_space()`.
- **Kernel Heap:** 16-byte aligned `kmalloc()`, `kcalloc()`, `krealloc()`, `kfree()` with magic corruption/double-free detection, coalescing, on-demand expansion, and `heap_validate()`.
- **Interrupts & Hardware:** ACPI MADT, Local APIC + 100 Hz calibrated LAPIC timer, IOAPIC, IRQ-driven PS/2 keyboard & COM1 serial, automatic 8259 PIC fallback.
- **Build & Self-Test:** `BUILD_TYPE=debug` (default) and `BUILD_TYPE=release` Makefile configurations, plus interactive `selftest`, `heap`, `mem`, and `apic` commands.

## Build on Fedora

```sh
sudo dnf install gcc make binutils qemu-system-x86 edk2-ovmf xorriso
```

Debug build (default) and QEMU launch:

```sh
make clean
make
make check
make run
```

Release build:

```sh
make clean
make BUILD_TYPE=release
make check
```

Inside QEMU, run `selftest`, `mem`, `heap`, `apic`, and `uptime`.
