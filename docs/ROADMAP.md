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
- **v0.5.0** — Ring 3 user mode, `SYSCALL`/`SYSRET` + `SWAPGS` + `TSS.rsp0`, Ring 3 fault isolation, ELF64 static loader (`AT_EXECFN` in `auxv`), 21-syscall POSIX layer, blocking console `CHARDEV`, static `libc`, first `/bin/` userland (`init`, `sh`, `hello`, `ls`, `cat`, `uname`, `faulttest`).
- **v0.6.0 (Current)** — Full Unix process & terminal model:
  - `/bin/init` runs as POSIX **PID 1** with orphan reparenting and `waitpid(-1, ..., WNOHANG)`.
  - `fork()` with O(1) refcounted PMM + **Copy-on-Write (CoW)** VMM page-table cloning & `#PF` fault splitting + `execve()`.
  - IPC `pipe()`, user-space `brk()`/`malloc()` and anonymous `mmap()`/`munmap()`.
  - Hardware FPU/SSE context switching (`FXSAVE`/`FXRSTOR`) for Ring 3 processes.
  - POSIX signals (`SIGINT` via `Ctrl+C`, `SIGTERM`, `SIGKILL`, `SIGPIPE`, `SIGCHLD`) + TTY `termios`/`winsize` `ioctl`.
  - Full-screen dark-slate ANSI terminal with **8-bit anti-aliased monospace font** (`9x18`, `make font` auto-detects **Fira Code** on Fedora) and **UTF-8 decoding**.
  - Upgraded `/bin/sh` with quotes, `;`, `&&`, `||`, pipelines (`|`), and redirection (`>`, `>>`, `<`), plus `/bin/grep`, `/bin/wc`, `/bin/sleep`, and `/bin/forktest`.

---

## Upcoming Milestones

- **v0.7.0 (Persistent Storage)** — PCI bus enumeration, `VirtIO-blk` block driver, VFS mount table (`/dev`, `/mnt`, `/proc`), and read/write `ext2` filesystem with POSIX hardlink support.
- **v0.8.0 – v0.9.0 (`mlibc` + Cross-Toolchain + Native `eagled` Init + Self-Hosting)** — Port `mlibc` (`sysdeps/eagleos`), build the `x86_64-eagleos` Binutils + GCC cross-toolchain, enable dynamic linking (`ld.so` with `$ORIGIN` RPATH support), add POSIX threads (`pthreads`) + Unix domain sockets + shared-memory `mmap` + VFS directory watches, replace the minimal supervisor with a declarative TOML init system (`eagled`, inspired by `launchd`/`dinit`), and cross-compile early real C tools (`dash`, `tcc` for first on-OS C builds, coreutils).
- **v0.10.0 (Networking & Unified Package Manager `pkg`)** — VirtIO-net/Ethernet, ARP, IPv4, UDP, TCP, DNS, BSD sockets, and the native `pkg` package manager (`.epkg` format supporting both Unix CLI tools and relocatable `.app` GUI bundles).
- **v0.11.0+ (Graphical Environment, Hybrid `.app` Desktop, & JVM Target)** — User-space **EagleOS Compositor**, vector font shaping (**FreeType + HarfBuzz** with Fira Code ligatures and full Unicode scripts), native GUI toolkit with built-in **Global Menu IPC**, **Top Panel**, **Dock**, drag-and-drop `/Applications` management, and long-term **Java / OpenJDK (Zero -> HotSpot)** port cross-bootstrapped from Linux JDK.

---

## Architectural Design: Packaging, Init, & Desktop UI

1. **Unified Package Manager (`pkg`) & `.epkg` Format:**
   - **CLI tools & shared libraries** (`type = "cli"`): install into standard POSIX hierarchy (`/usr/bin`, `/usr/lib`, `/usr/include`, `/usr/share/man`) so shells and compilers work unchanged.
   - **GUI applications** (`type = "app"`): installed either via `pkg install` or manual drag-and-drop as a single relocatable bundle format:
     ```text
     Example.app/
     ├── Info.toml          # Unique app id (e.g., org.eagleos.editor), name, exec, icon, requires
     ├── bin/example        # ELF64 executable (DT_RUNPATH=$ORIGIN/../lib; locates bundle via AT_EXECFN)
     ├── lib/               # Optional private read-only shared libraries (.so)
     └── resources/         # Icons, fonts, UI assets
     ```
2. **Three-Tier GUI App Discovery (No `.desktop` Wrappers):**
   - `/System/Applications` (core OS apps), `/Applications` (system-wide `pkg`/admin), `~/Applications` (user drag-and-drop, no root needed), watched live via VFS directory-change events.
3. **Dependencies & Space Deduplication (No Cross-Bundle Borrowing):**
   - Core system libs live once in `/usr/lib`; identical private `.app/lib/*.so` files are marked read-only (`0444`/`0555`) and **content-addressed hardlinked** onto a single `ext2` inode.
   - Dragged `.app` bundles can either be 100% self-contained or declare `requires` in `Info.toml`, prompting a one-click `pkg` dependency install tracked in `pkg`'s graph.
4. **Clean Uninstall & Drag-to-Trash Hygiene:**
   - Runtime data is scoped by `Info.toml` `id` under `~/.cache/apps/<id>/` (caches/logs/temp) and `~/.local/state/apps/<id>/` (settings/data). Emptying Trash wipes caches, drops `pkg` dependency references for `pkg autoremove`, and prompts before deleting saved settings.
5. **Native Init (`eagled`) & Global Menu Compositor:**
   - `eagled` manages system/user services via `/System/Services/*.toml` and `/etc/services/*.toml` (dependency ordering + supervision, avoiding Linux-only `systemd` couplings).
   - Native GUI windows register structured menu trees over compositor IPC for the Top Panel; third-party apps receive a clean `[App Name] -> Hide / Quit` fallback menu.
