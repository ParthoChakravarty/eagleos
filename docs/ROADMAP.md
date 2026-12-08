# EagleOS Roadmap (Path A: Native POSIX.1-2024 Kernel + mlibc + Hybrid .app Desktop)

EagleOS follows **Path A**: an independent x86-64 Unix-like kernel with a clean
POSIX-oriented syscall boundary, paired with **mlibc** (via `sysdeps/eagleos`)
and an `x86_64-eagleos` GCC/Binutils cross-toolchain so portable Linux and BSD
open-source software compiles cleanly for EagleOS.

---

## Completed & Current Milestones

- **v0.1.0** — Limine boot, GDT/TSS/IDT, framebuffer console, PMM, early shell.
- **v0.2.0** — Minimal VMM, ACPI MADT parser, Local APIC + 100 Hz LAPIC timer, IOAPIC, IRQ-driven PS/2 keyboard & COM1 serial.
- **v0.3.0** — Spinlocks, `kpanic()`/`KASSERT()`, freestanding string/memory utilities, full 4-level VMM (unmap + per-process address spaces), kernel heap (`kmalloc`/`kcalloc`/`krealloc`/`kfree`), debug/release builds.
- **v0.4.0** — Preemptive kernel threads (`kernel/sched/`, `context_switch.S`, timer sleep/join), thread-safe console, hardware-safe COM1 probe, POSIX-layered VFS, writable RAMFS, Limine-loaded USTAR initramfs, fixed hybrid `make iso`.
- **v0.5.0** — Ring 3 user mode, `SYSCALL`/`SYSRET` + `SWAPGS` + `TSS.rsp0`, Ring 3 fault isolation, ELF64 static loader (`AT_EXECFN`), blocking console `CHARDEV`, static `libc`, first `/bin/` userland.
- **v0.6.0** — POSIX PID 1 `/bin/init`, `fork()` with Copy-on-Write (CoW) paging + `execve()`, `pipe()`, `brk()`/`malloc()`, `mmap()`/`munmap()`, `FXSAVE`/`FXRSTOR`, POSIX signals, TTY `termios`/`winsize`, full-screen dark-slate UTF-8 anti-aliased console (`make font` supports Fira Code), upgraded `/bin/sh` (`;`, `&&`, `||`, `|`, redirection).
- **v0.7.0 (Current — Persistent Storage & Hardware Acceleration)**:
  - PCI bus enumeration (`kernel/drivers/pci.c`) with `pci` / `lspci` inspection.
  - Block device abstraction (`blkdev`) and legacy **VirtIO-blk PCI** driver (`/dev/vda`) using low-32 physically contiguous DMA pages.
  - Multi-mount **VFS mount table** (`/` RAMFS, `/dev` devfs with `/dev/tty`, `/dev/null`, `/dev/zero`, `/mnt` persistent `ext2`) + `mount` inspection.
  - Full read/write **`ext2` filesystem** (12 direct + single/double indirect blocks, bitmap allocation/freeing, directories, truncation, deferred unlink, and **POSIX hardlinks** via `SYS_LINK` / `/bin/ln` — verified with `e2fsck -fn`).
  - **RAM shadow framebuffer backbuffer** (`framebuffer_enable_backbuffer()`) eliminating slow uncached VRAM reads when scrolling on real laptops.
  - Baked-in `/bin/ls` TTY pipe detection (`-1` auto-mode) and child `SIGINT` `Ctrl+C` restoration.

---

## Upcoming Milestones

- **v0.8.0 – v0.9.0 (`mlibc` + Cross-Toolchain + Native `eagled` Init + Self-Hosting)** — Port `mlibc` (`sysdeps/eagleos`), build the `x86_64-eagleos` Binutils + GCC cross-toolchain, enable dynamic linking (`ld.so` with `$ORIGIN` RPATH support), add POSIX threads (`pthreads`) + Unix domain sockets + shared-memory `mmap` + VFS directory watches, add AHCI/NVMe drivers for bare-metal disk persistence, build declarative TOML init (`eagled`), and cross-compile real upstream C tools (`dash`, `tcc`, coreutils/Toybox).
- **v0.10.0 (Networking & Unified Package Manager `pkg`)** — VirtIO-net/Ethernet, ARP, IPv4, UDP, TCP, DNS, BSD sockets, and the native `pkg` package manager (`.epkg` format supporting both Unix CLI tools and relocatable `.app` GUI bundles).
- **v0.11.0+ (Graphical Environment, Hybrid `.app` Desktop, & JVM Target)** — User-space **EagleOS Compositor**, vector font shaping (**FreeType + HarfBuzz** with Fira Code ligatures), native GUI toolkit with built-in **Global Menu IPC**, **Top Panel**, **Dock**, drag-and-drop `/Applications` management (with hardlink/reflink dedup & ID-scoped Trash hygiene), and long-term **Java / OpenJDK (Zero -> HotSpot)** port.
