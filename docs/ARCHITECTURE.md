# EagleOS Architecture (v0.8.1)

## `mlibc` Kernel ABI & Cross-Toolchain

- **Thread-Local Storage (`IA32_FS_BASE`):** `SYS_TCB_SET` (`32`) writes `IA32_FS_BASE` (`0xC0000100`) and stores `user_fs_base` in `struct kthread`. The scheduler saves/restores `IA32_FS_BASE` on Ring 3 transitions, preserves it across `fork()`, and clears it on `execve()`.
- **CMOS RTC & POSIX Clocks (`kernel/drivers/rtc.c`):** Reads CMOS registers (`0x70`/`0x71`) at boot using double-read consistency and Howard Hinnant's civil calendar conversion, serving `CLOCK_REALTIME` and `CLOCK_MONOTONIC` via `SYS_CLOCK_GETTIME` (`35`).
- **Descriptor Flags & Directory Streaming (`kernel/fs/vfs.c`):** Tracks per-FD `VFS_FD_CLOEXEC` flags (`O_CLOEXEC`, `F_DUPFD_CLOEXEC`, `F_SETFD`) automatically closed on `process_execve()`, provides `vfs_fstat()`, `vfs_fcntl()`, `vfs_getdents()`, `vfs_is_tty()`, and `vfs_pread()`.
- **Memory Protection & File-Backed `mmap`:** `process_mmap()` supports `MAP_ANONYMOUS`, `MAP_PRIVATE` file mappings via `vfs_pread()`, and `MAP_FIXED`; `process_mprotect()` updates PTE write/NX flags via `vmm_protect_range()`, splitting CoW pages when granting write permissions.
- **Cross-Toolchain (`toolchain/`):** `build-toolchain.sh` fetches and patches Binutils 2.43.1, GCC 14.4.0, and `mlibc` 5.0.0 with `toolchain/mlibc-sysdeps/eagleos/`, compiling a full `x86_64-eagleos` sysroot and linking standard C11 programs (`userland/examples/mlibc_hello.c`).

## Storage Split & Runtime Startup (v0.8.1)

- **Boot RAMFS vs. Persistent `ext2`:** Essential boot binaries, `toybox`, and `/etc/localtime` live in `initramfs/` (unpacked into RAMFS at `/`). Heavier ported tools live in `diskfs/bin/`, seeded into `build/disk.img` via `mkfs.ext2 -d` and mounted at `/mnt/bin`.
- **Default Environment & PATH Traversal:** `kernel/core/elf.c` initializes `PATH=/bin:/mnt/bin`. `/bin/sh` searches all colon-separated `$PATH` entries for both execution and Tab completion, and `mlibc`'s `LibraryGuard` populates `environ` and C locale facets before `main()`.
- **Stream Type Detection:** `vfs_lseek()` returns `-ESPIPE` on `VFS_TYPE_PIPE` and `SYS_LSEEK` returns `-ESPIPE` on `/dev/tty`, allowing `mlibc`'s `fd_file::determine_type()` to classify pipes and TTYs accurately as non-seekable streams.
