# EagleOS Architecture (v0.6.0)

## Process Lifecycle & Copy-on-Write Memory

- **PMM Reference Counting (`kernel/mm/pmm.c`):** Tracks a 16-bit reference count per physical page (`0` = free, `1..65534` = shared owners, `0xFFFF` = reserved/metadata), providing O(1) allocation, double-free rejection, and shared CoW ownership.
- **CoW `fork()` (`kernel/mm/vmm.c`, `kernel/sched/sched.c`, `kernel/core/exception.c`):**
  1. `vmm_clone_address_space_cow()` shares all present lower-half user pages between parent and child, marking writable pages read-only with software bit `VMM_FLAG_COW` (`1 << 9`) and incrementing PMM refcounts.
  2. When either process writes to a CoW page, the CPU raises a Ring 3 write `#PF` (`err & 7 == 7`). `exception_handler()` invokes `vmm_handle_cow_fault()`—which either promotes the page in-place if `refcount == 1` or copies it to a fresh physical frame—and `exceptions.S` returns via `iretq` to transparently retry the instruction.
  3. Kernel writes into user buffers (e.g., `sys_read`) trigger `vmm_handle_cow_fault()` inside `vmm_check_user_range()` so CoW pages never cause spurious `-EFAULT`.
- **`execve()` & User Memory:** `process_execve()` replaces the active address space in place and jumps directly into Ring 3 via `enter_usermode()`. `process_brk()` and `process_mmap()`/`process_munmap()` provide dynamic user memory (`libc/malloc.c`).
- **FPU/SSE State:** `fpu_enable_hw()` enables `OSFXSR` + `OSXMMEXCPT` at boot; `sched.c` saves/restores 512-byte 16-byte-aligned `FXSAVE`/`FXRSTOR` state on user context switches while keeping `kernel.elf` strictly free of SSE/x87 instructions.

## IPC, Signals, & UTF-8 Anti-Aliased Terminal

- **Pipes (`kernel/ipc/pipe.c`):** 4 KiB circular ring buffer exposed as two `VFS_TYPE_PIPE` vnodes; closing all writers yields EOF (`0`), closing all readers yields `-EPIPE` + `SIGPIPE`.
- **Signals & TTY (`kernel/core/console.c`, `kernel/sched/sched.c`):** Supports `SIGINT`, `SIGTERM`, `SIGKILL`, `SIGPIPE`, `SIGCHLD`, `TCGETS`/`TCSETS`, `TIOCGPGRP`/`TIOCSPGRP`, and `TIOCGWINSZ`. Pressing `Ctrl+C` while `EAGLEOS_ISIG` is set immediately sends `SIGINT` to the foreground PID.
- **Console Rendering:** Full-screen `#0D1117` dark-slate ANSI/SGR terminal decoding UTF-8 codepoints and alpha-blending an 8-bit `9x18` monospace glyph atlas (`scripts/gen_font.py` auto-detects Fira Code on Fedora).
