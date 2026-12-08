# EagleOS Roadmap (Path A: Native POSIX.1-2024 Kernel + mlibc)

EagleOS follows **Path A**: an independent x86-64 Unix-like kernel with a clean
POSIX-oriented syscall boundary, paired with **mlibc** (via a custom `sysdeps/eagleos`
port) and an `x86_64-eagleos` GCC/Binutils cross-toolchain so portable Linux and
BSD open-source software compiles cleanly for EagleOS.

## Milestones

- **v0.1.0** — Limine boot, GDT/TSS/IDT, framebuffer console, PMM, early shell.
- **v0.2.0** — Minimal VMM, ACPI MADT parser, Local APIC + 100 Hz LAPIC timer, IOAPIC, IRQ-driven PS/2 keyboard & COM1 serial.
- **v0.3.0 (Current — Phase 2 Complete)** — SMP-ready spinlocks, `kpanic()`/`KASSERT()`, freestanding string/memory utilities, full 4-level VMM (`vmm_unmap_page`, `vmm_translate`, per-process address spaces with shared higher-half kernel PDPTs), 16-byte aligned coalescing kernel heap (`kmalloc`/`kcalloc`/`krealloc`/`kfree`), POSIX `errno.h`, debug/release builds, and `selftest`.
- **v0.4.0** — Preemptive kernel threads (`kernel/sched/`), timer sleep queues, VFS core (separating open file descriptions from file descriptors), and Limine-loaded `tar` initramfs + RAMFS (`kernel/fs/`).
- **v0.5.0** — Ring 3 user mode, `SYSCALL`/`SYSRET` + `SWAPGS` + `TSS.rsp0`, ELF64 loader, initial TTY/termios layer, and first standalone userland `init` + `sh`.
- **v0.6.0** — PCI enumeration, VirtIO-blk block driver, and read/write `ext2` filesystem.
- **v0.7.0+** — `fork()`/`execve()`/`waitpid()` with CoW paging, `mlibc` port + `x86_64-eagleos-gcc` toolchain, coreutils, networking, and user-space GUI.
