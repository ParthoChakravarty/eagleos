# EagleOS v0.6.0

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.6.0

- **Full Unix Process Model:** POSIX **PID 1** `/bin/init`, `fork()` with Copy-on-Write (CoW) paging, `execve()`, `waitpid(-1, ..., WNOHANG)`, and orphan reparenting.
- **IPC, Dynamic Memory, & FPU/SSE:** 4 KiB kernel `pipe()`, `brk()`/`malloc()`, anonymous `mmap()`/`munmap()`, and hardware `FXSAVE`/`FXRSTOR` context switching for Ring 3 processes.
- **Signals & TTY (`termios`):** `SIGINT` (`Ctrl+C` interrupts running foreground processes), `SIGTERM`, `SIGKILL`, `SIGPIPE`, `TCGETS`/`TCSETS`, `TIOCSPGRP`, and `TIOCGWINSZ`.
- **Full-Screen UTF-8 Anti-Aliased Console:** Crisp `9x18` 8-bit anti-aliased monospace typography, dark-slate ANSI SGR colors, and UTF-8 decoding (box drawing, arrows, symbols).
- **Upgraded `/bin/sh` & Pipeline Utilities:** Quotes, `;`, `&&`, `||`, pipelines (`|`), redirection (`>`, `>>`, `<`), plus `/bin/grep`, `/bin/wc`, `/bin/sleep`, and `/bin/forktest`.

## Build & Run on Fedora

```sh
make clean
make
make check
make run
```

Want **Fira Code** in the EagleOS console on Fedora?

```sh
sudo dnf install fira-code-fonts python3-pillow
make font
make clean && make && make run
```
