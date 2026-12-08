# EagleOS v0.8.1

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.8.1

- **Stabilized `mlibc` Runtime & Startup:** Added `LibraryGuard` in `sysdeps/eagleos/generic/entry.cpp` so `.init_array` runs `__mlibc_initLocale()` and populates `environ` (`getenv`/`env`), added `sys_sigaction`, `sys_sigprocmask`, `sys_umask`, `sys_readlink`/`sys_readlinkat`, and userspace `*at()` path tracking (`sys_openat`, `sys_mkdirat`, `sys_unlinkat`, `sys_faccessat`, `sys_stat(fd_path)`).
- **POSIX Pipe/TTY Seek Semantics:** `vfs_lseek()` and `SYS_LSEEK` now return `-ESPIPE` on pipes and `/dev/tty`, eliminating `io_seek() error 9` and stdio flush warnings in piped `mlibc` binaries.
- **Split RAMFS + Persistent `ext2` Userland (`/bin:/mnt/bin`):** Minimal boot initramfs (`/bin/init`, `/bin/sh`, native coreutils, stripped `mlibc_hello`, 33-applet static `toybox`, `/etc/localtime`), with heavier ports (`lua`, `awk`, `dash`, `kilo`, `tr`) seeded from `diskfs/bin/` into `/mnt/bin` on persistent `ext2` and resolved via `PATH=/bin:/mnt/bin` (including `/bin/sh` Tab completion).
- **Reproducible Toolchain Sync:** `./toolchain/build-toolchain.sh --from=3` and `--from=5` automatically sync `toolchain/mlibc-sysdeps/eagleos` into `toolchain/src/mlibc` and strip `mlibc_hello`.
- **Ring 3 ABI Self-Tests (`/bin/abitest`):** Verifies TLS across `sleep`/`fork`, `O_CLOEXEC` across `execve`, RTC/monotonic clocks, `getdents`, `isatty`, pipe `-ESPIPE` seek behavior, file-backed `mmap`, and `mprotect`.

## Build & Run on Fedora 45

```sh
make clean
make disk
make
make check
make run
```

## Rebuild Static `mlibc` (After Copying Local Toolchain Cache)

```sh
./toolchain/build-toolchain.sh --from=5
./scripts/reconfigure-toybox.sh
make disk && make && make check && make run
```
