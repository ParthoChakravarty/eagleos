# EagleOS v0.9.0-9.1A

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.9.0-9.1A (Phase 9.1A — Kernel POSIX Core)

- **Clean 3-Arg `SYS_EXECVE(path, argv, envp)`:** Removed hardcoded kernel `default_env[]` from `kernel/core/elf.c`. PID 1 (`/bin/init`) establishes the default environment (`PATH=/bin:/mnt/bin`, `HOME=/home/user`, `TERM=ansi`, `OS=EagleOS`), `/bin/sh` forwards its `envp`, and `mlibc::sys_execve` passes userspace `envp` through directly (supporting `env -i` and custom child environments).
- **Raised Kernel Limits:** Bumped `ELF_MAX_ARGS` to `64`, added `ELF_MAX_ENVS = 64` with a compact 16 KiB exec string pool, raised initial user stack to 64 KiB, and raised `VFS_MAX_FDS` from `32` to `64`.
- **`SYS_FTRUNCATE` (`45`):** Full shrink and zero-fill extend across VFS, `ramfs`, `ext2` (freeing tail direct/indirect/double-indirect blocks cleanly), and `mlibc`.
- **`SYS_RENAME` (`46`):** Atomic in-place file overwrite, directory move (updating `".."` and parent `i_links_count` on `ext2`), empty target directory enforcement (`-ENOTEMPTY`), cycle prevention (`-EINVAL`), and cross-mount `-EXDEV` across VFS, `ramfs`, `ext2`, and `mlibc` (`sys_rename` + `sys_renameat`).
- **One-Time Relocatable Toolchain Setup:** `./scripts/setup-toolchain.sh <old-eagleos-dir>` symlinks your existing compiler and generates sysroot-pinned wrappers in `toolchain/bin/` so GCC never silently links an older release's sysroot.

## Quick Start After Extracting on Fedora 45

```sh
./scripts/setup-toolchain.sh ../EagleOS-v0.8.1-source/eagleos
./toolchain/build-toolchain.sh --from=5
make disk && make && make check && make run
```
