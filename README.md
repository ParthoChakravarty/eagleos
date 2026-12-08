# EagleOS v0.4.0

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.4.0

- **Preemptive Kernel Threads:** Round-robin scheduler (`kernel/sched/sched.c` + `context_switch.S`) driven by the 100 Hz LAPIC timer, with `kthread_create`, `kthread_join`, `sched_yield`, `sched_sleep_ms`, `ps`, and `sleep`.
- **POSIX VFS + Writable RAMFS + USTAR Initramfs:** Separate vnodes, open file descriptions (`dup`/`dup2`), and FD tables, populated at boot from `/boot/initramfs.tar` via Limine's module request.
- **Shell File Commands:** `pwd`, `cd`, `ls`, `cat`, `stat`, `mkdir`, `touch`, `write`, `rm`, `rmdir`, `ps`, `sleep`, and an expanded 5-part `selftest`.
- **Fixed Hybrid ISO Build:** Corrected `--efi-boot-image` in `make iso` so `xorriso` generates a bootable hybrid UEFI/BIOS ISO cleanly.
- **Real-Hardware Serial Resilience:** Probes the 16550A scratch register before touching COM1 so machines without legacy serial ports never hang.

## Build & Run on Fedora

```sh
make clean
make
make check
make run
```

Build and boot the hybrid ISO:

```sh
make iso
make run-iso
```
