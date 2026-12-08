# EagleOS v0.9.0

EagleOS is an independent, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.9.0

- **69-Syscall POSIX Kernel ABI (`0..68`):** 3-arg `SYS_EXECVE` with user-owned `envp`, `SYS_FTRUNCATE`, `SYS_RENAME`, native mount-crossing vnode `*at()` syscalls (`openat`, `fstatat`, `mkdirat`, `unlinkat`, `faccessat`, `renameat`), 64-bit kernel `SYS_SIGPROCMASK`, process-group job control (`setpgid`/`getpgid` + group `kill`/`Ctrl+C`), raised limits (`VFS_MAX_FDS=64`, `ELF_MAX_ARGS=64`, 256 KiB user stack), and POSIX-seconds `/bin/sleep`.
- **Dynamic Linking (`ld.so` + Shared `mlibc` + `$ORIGIN` RPATH):** Kernel `ET_DYN`/PIE & `PT_INTERP` loader with `AT_BASE`, permanently relocatable `x86_64-eagleos` cross-toolchain (`toolchain/prefix/sysroot`), full `/lib/{ld.so,libc.so,libpthread.so,libm.so,...}` runtime, and verified `mlibc_dyn` + `libdemo.so` (`-Wl,-rpath,'$ORIGIN'`).
- **Concurrency & Shared IPC:** Kernel `SYS_CLONE`, `SYS_THREAD_EXIT`, `SYS_GETTID`, physical-address-keyed blocking `SYS_FUTEX_WAIT`/`WAKE`, full `mlibc` `pthreads` (`pthread_create`, `pthread_join`, `pthread_mutex`, `pthread_cond`, per-thread `__thread` TLS), `VMM_FLAG_SHARED` `MAP_SHARED` across `fork()`, `AF_UNIX` `SOCK_STREAM` sockets, and unified `SYS_POLL`.
- **Dual Storage (VirtIO-blk + Bare-Metal SATA AHCI):** PCI `01:06` AHCI driver (`kernel/drivers/ahci.c`) with AHCI 1.3.1 BIOS/OS handoff, `IDENTIFY DEVICE`, and 48-bit `READ/WRITE DMA EXT` (`/dev/sda`, `/dev/sdb`), automatic `ext2` mounting at `/mnt`, and both `make run` (VirtIO) and `make run-ahci` (ICH9 AHCI).
- **Declarative TOML Init (`eagled` + `eaglectl`):** Dynamic PID 1 supervisor reading `/etc/eagled.toml` with dependency ordering (`after`), restart policies, orphan reaping, and live `/run/eagled.sock` control (`eaglectl status|start|stop|restart|reload|reboot|poweroff`), with safe fallback to `/bin/init`.
- **Reproducible Dynamic Ports & Native C Self-Hosting (`ports/`):** `./ports/build-ports.sh` (`make ports`) cross-compiles dynamic `toybox`, `lua`, `kilo`, `dash`, and Tiny C Compiler (`tcc`) + stages the native C SDK into `/mnt/usr/{include,lib}` on a 32 MiB `ext2` disk image.

## Quick Start on Fedora 45

```sh
# 1. Link your existing relocatable Phase 9.2+ toolchain (instant, zero GCC rebuild)
./scripts/setup-toolchain.sh ~/Downloads/EagleOS-v0.9.0-9.4-source/eagleos

# 2. Rebuild mlibc + stage /lib/*.so + compile /bin/eagled & verification apps
./toolchain/build-toolchain.sh --from=5

# 3. Build dynamic ports (toybox, lua, kilo, dash, tcc + native C SDK)
make ports

# 4. Build 32 MiB ext2 disk, kernel, initramfs, run ELF checks, and boot QEMU (AHCI)
rm -f build/disk.img
make disk && make && make check && make run-ahci
```

Inside EagleOS v0.9.0:

```sh
uname -a
eaglectl status
eaglectl start heartbeat && eaglectl status && eaglectl stop heartbeat
abitest
mlibc_dyn
pthread_test
ipc_test
tcc /mnt/hello_native.c -o /mnt/hello_native && /mnt/hello_native
```
