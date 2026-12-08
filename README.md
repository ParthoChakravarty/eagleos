# EagleOS v0.5.0

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.5.0

- **Ring 3 User Mode & `SYSCALL`/`SYSRET`:** Hardware privilege isolation with `SWAPGS`, `TSS.rsp0`, user-pointer validation (`-EFAULT`), and crash-isolated Ring 3 exception handling.
- **ELF64 Static Loader:** Loads real x86-64 executables from VFS with System V AMD64 `argc`/`argv`/`envp`/`auxv` (including `AT_EXECFN`).
- **First Standalone Ring 3 Userland (`/bin/`):**
  - `/bin/init` — First Ring 3 process (supervises and respawns `/bin/sh`).
  - `/bin/sh` — Standalone interactive shell with visible cursor, Left/Right/Home/End/Delete line editing, Up/Down command history, and `Tab` command/path completion.
  - `/bin/hello`, `/bin/ls` (`-l`, `-a`, `-la`), `/bin/cat`, `/bin/uname` (`-asrmn`), and `/bin/faulttest` (`null`, `div0`, `kread`, `badptr`).
- **Bare-Metal & Console Polish:** O(1) bitmap-backed `pmm_free_page()` (eliminating multi-second pauses on 8+ GiB laptops), visible framebuffer cursor, ANSI escape engine, and expanded `5x7` font glyphs (`@`, `$`, `%`, `^`, `&`, `\`, `{`, `}`, `~`, `` ` ``).

## Build & Run on Fedora

```sh
make clean
make
make check
make run
```

Build and boot the hybrid UEFI/BIOS ISO:

```sh
make iso
make run-iso
```
