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
- **v0.4.0** — Preemptive kernel threads (`kernel/sched/`, `context_switch.S`, timer sleep/join), thread-safe console, hardware-safe COM1 probe, POSIX-layered VFS (vnodes, open file descriptions, FD tables, `dup`/`dup2`, deferred unlink), writable RAMFS, Limine-loaded USTAR initramfs, and fixed hybrid `make iso`.
- **v0.5.0 (Current)** — Ring 3 user mode, `SYSCALL`/`SYSRET` + `SWAPGS` + `TSS.rsp0`, Ring 3 fault isolation (process crashes never panic the kernel), ELF64 static loader with System V `auxv` (`AT_EXECFN` for future relocatable `.app` bundles), 21-syscall POSIX layer with `vmm_check_user_range()` guards, blocking console `CHARDEV` vnode (`fd 0/1/2`), minimal static `libc` (`crt0.S`), standalone Ring 3 `/bin/init`, `/bin/sh` (visible cursor, Left/Right/Home/End/Delete, Up/Down history, `Tab` completion), `/bin/hello`, `/bin/ls`, `/bin/cat`, `/bin/uname`, `/bin/faulttest`, expanded `5x7` font glyphs (including `@`), and O(1) bitmap-backed PMM free.

---

## Upcoming Milestones

- **v0.6.0 (Full Unix Process & Terminal Model)** — `fork()` with Copy-on-Write (CoW) page fault handling, `execve()`, `pipe()`, user-space `mmap()`/`brk()`, FPU/SSE `FXSAVE`/`FXRSTOR` context switching, POSIX signals (`SIGINT`, `SIGCHLD`, `SIGTERM`), and `/dev/tty` with `termios` (canonical vs. raw mode, `TIOCGWINSZ`, foreground process groups).
- **v0.7.0 (Persistent Storage)** — PCI bus enumeration, `VirtIO-blk` block driver, VFS mount table (`/dev`, `/mnt`, `/proc`), and read/write `ext2` filesystem with hardlink support.
- **v0.8.0 – v0.9.0 (`mlibc` + Cross-Toolchain + IPC)** — Port `mlibc` (`sysdeps/eagleos`), build the `x86_64-eagleos` Binutils + GCC cross-toolchain, enable dynamic linking (`ld.so` with `$ORIGIN` RPATH support), add Unix domain sockets + shared-memory `mmap` IPC, and add VFS directory-change notifications (`kqueue`/`inotify`-style). Port early real C programs (e.g., `dash`, `tcc`, coreutils).
- **v0.10.0 (Networking & Package Manager `pkg`)** — VirtIO-net/Ethernet, ARP, IPv4, UDP, TCP, DNS, BSD sockets, and the native `pkg` package manager supporting both CLI tools and unified `.app` GUI bundles.
- **v0.11.0+ (Graphical Environment & Hybrid `.app` Desktop)** — User-space **EagleOS Compositor**, native GUI toolkit with built-in **Global Menu IPC**, **Top Panel**, **Dock**, and macOS-inspired drag-and-drop application management.

---

## Architectural Design: Hybrid `.app` Bundles, `pkg`, and Desktop UI

1. **Unified GUI Packaging Format (`.app` Bundles):**
   Both `pkg install` and drag-and-drop use one single relocatable bundle format:
   ```text
   Example.app/
   ├── Info.toml          # Unique app id (e.g., org.eagleos.editor), name, exec, icon, requires
   ├── bin/example        # ELF64 executable (DT_RUNPATH=$ORIGIN/../lib; locates bundle via AT_EXECFN)
   ├── lib/               # Optional private read-only shared libraries (.so)
   └── resources/         # Icons, fonts, UI assets
   ```
2. **Three-Tier Auto-Discovery (No `.desktop` Wrappers):**
   The Application Menu and Dock watch three directories via VFS directory-change events:
   - `/System/Applications` — Core OS GUI apps (Terminal, Files, Settings).
   - `/Applications` — System-wide apps (`pkg` or admin drag-and-drop).
   - `~/Applications` — Per-user drag-and-drop installs (no root privileges required).
3. **Dependencies & Space Deduplication (No Cross-Bundle Borrowing):**
   - Apps **never** load libraries out of another app's `.app` bundle.
   - Core system libraries (`mlibc`, EagleOS GUI toolkit, TLS, codecs) live once in `/usr/lib`.
   - Identical private libraries shipped inside multiple `.app/lib/` folders are marked read-only (`0444`/`0555`) and **content-addressed hardlinked** onto a single `ext2` inode so disk space is not duplicated.
   - A dragged `.app` may either be 100% self-contained or declare `requires = ["libdep >= 1.2"]` in `Info.toml`; on drop/launch, the app manager checks `/usr/lib` and offers a one-click `pkg` install for any missing shared dependency (and tracks it in `pkg`'s dependency graph).
4. **Clean Uninstall & Drag-to-Trash Hygiene:**
   - Every app's runtime data is scoped by its `Info.toml` `id` into two predictable locations:
     - `~/.cache/apps/<id>/` (caches, logs, temporary files)
     - `~/.local/state/apps/<id>/` (user settings and app state)
   - Emptying Trash on a `.app` bundle automatically deletes `~/.cache/apps/<id>/`, unregisters its dependency reference in `pkg` (so unused shared dependencies are reclaimed via `pkg autoremove`), and prompts once whether to keep or delete `~/.local/state/apps/<id>/` (protecting user data during drag-to-replace upgrades).
5. **Native Global Menu Bar + Dock:**
   - Native EagleOS windows register structured menu trees directly with the compositor over IPC; the top panel renders the focused window's menus.
   - Third-party ported apps without native menu IPC receive a clean default `[App Name] -> Hide / Quit` menu automatically.
