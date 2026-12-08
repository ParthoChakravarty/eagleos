# EagleOS Architecture (v0.9.0)

## Kernel & Syscall ABI (`0..68`)

- **Process, Thread, & Memory Model (`kernel/sched/sched.c`, `kernel/mm/vmm.c`):** Separates process TGID (`pid`) from per-thread `tid`. Sibling threads created via `SYS_CLONE` (`56`) share a refcounted `struct vmm_address_space` (`brk_base`/`brk_end`/`mmap_next`) and `struct vfs_fd_table` (`VFS_MAX_FDS = 64`), while keeping independent `IA32_FS_BASE` TLS (`SYS_TCB_SET`) and kernel stacks. `VMM_FLAG_SHARED` preserves shared physical mappings across `fork()` without CoW splitting, enabling cross-process futexes (`SYS_FUTEX_WAIT`/`WAKE` keyed by physical address).
- **Dynamic ELF64 Loader (`kernel/core/elf.c`):** Loads static `ET_EXEC`, PIE `ET_DYN` (`0x400000`), and `PT_INTERP` (`/lib/ld.so` at `0x40000000`), emitting `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`, `AT_BASE`, `AT_ENTRY`, `AT_RANDOM`, and `AT_EXECFN` on a 256 KiB initial user stack with user-provided `argv`/`envp` (`ELF_MAX_ARGS=64`, `ELF_MAX_ENVS=64`).
- **Mount-Crossing VFS & Storage (`kernel/fs/vfs.c`, `ext2.c`, `ahci.c`, `virtio_blk.c`):** Supports native vnode-relative `*at()` syscalls (`47..52`) that hop mount boundaries both downward and upward (`..`), arbitrary `SYS_FTRUNCATE` (`45`), atomic `SYS_RENAME` (`46`), and dual `VirtIO-blk` + PCI `01:06` SATA AHCI block drivers (`IDENTIFY DEVICE`, 48-bit `READ/WRITE DMA EXT`, AHCI 1.3.1 `BOHC` handoff).
- **IPC & Signals (`kernel/ipc/unix_sock.c`, `pipe.c`, `sched.c`):** 64-bit `SYS_SIGPROCMASK` (`53`), process-group job control (`SYS_SETPGID`/`GETPGID` `54..55`, group `kill`, foreground `Ctrl+C`), `AF_UNIX` `SOCK_STREAM` sockets (`61..67`), and unified `SYS_POLL` (`68`) over pipes, sockets, and `/dev/tty`.

## Dynamic Userland, `eagled`, & Self-Hosting (`ports/`)

- **Relocatable Cross-Toolchain & `mlibc` (`toolchain/`):** Binutils 2.43.1, GCC 14.4.0 (`--enable-initfini-array`, internal `prefix/sysroot`), and `mlibc` 5.0.0 (`-Ddefault_library=both`) staging `/lib/{ld.so,libc.so,libpthread.so,libm.so,libdl.so,librt.so,libutil.so,libresolv.so,libssp.so}`.
- **Declarative PID 1 (`userland/eagled/`):** `/bin/eagled` parses `/etc/eagled.toml`, sequences `[[service]]` units by `after` dependencies, enforces restart policies, and serves live `eaglectl` commands over `/run/eagled.sock` (falling back to `/bin/init` if absent).
- **Reproducible Dynamic Ports (`ports/`):** Recipes build dynamic `toybox` into RAMFS and dynamic `lua`, `kilo`, `dash`, and Tiny C Compiler (`tcc`) + native C SDK (`/mnt/usr/{include,lib}`) onto a 32 MiB persistent `ext2` image (`build/disk.img`).
