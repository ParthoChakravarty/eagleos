# EagleOS Architecture (v0.4.0)

## Multitasking (`kernel/sched/`)

- Preemptive round-robin kernel scheduler driven by the 100 Hz LAPIC timer (`50 ms` default time slice).
- `irq_dispatch()` sends APIC/PIC EOI **before** invoking `sched_on_tick()`, ensuring timer interrupts continue firing across preemptive context switches.
- `context_switch.S` saves/restores System V AMD64 callee-saved registers (`rbp`, `rbx`, `r12`–`r15`, `rsp`), and launches new threads through `kthread_trampoline` -> `kthread_bootstrap` with 16-byte stack alignment.
- Supports `kthread_create()`, `kthread_join()`, `kthread_exit()`, `sched_yield()`, `sched_sleep_ms()`, and automatic zombie stack reclamation.

## Virtual Filesystem & Storage (`kernel/fs/`)

- **Three-layer POSIX separation:**
  1. `struct vfs_node`: filesystem vnode with reference counting, mode, size, type, and operation vtable (`vfs_ops`).
  2. `struct vfs_file`: open file description holding offset, access flags, and refcount (shared across `vfs_dup` / `vfs_dup2` and future `fork()`).
  3. `struct vfs_fd_table`: per-context descriptor table mapping integer FDs to `struct vfs_file *`.
- **RAMFS:** Writable in-memory filesystem with dynamic heap-backed file buffers, directory trees, `.`/`..` traversal, and POSIX deferred deletion when an open file is unlinked.
- **TarFS:** Unpacks the Limine-loaded USTAR `/boot/initramfs.tar` module into the mounted `/` RAMFS at boot.
