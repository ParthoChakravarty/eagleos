# EagleOS v0.9.0-9.3

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.9.0-9.3 (Phase 9.3 — `pthreads`, Futexes, `MAP_SHARED`, `AF_UNIX`, & `poll()`)

- **POSIX Threads (`pthreads`) & Kernel Futexes (`56..60`):** Separated process TGID (`pid`) from per-thread `tid`, added refcounted shared `vmm_address_space` (with shared `brk_base`/`brk_end`/`mmap_next`) and `vfs_fd_table`, implemented `SYS_CLONE`, `SYS_THREAD_EXIT`, `SYS_GETTID`, and physical-address-keyed blocking `SYS_FUTEX_WAIT`/`SYS_FUTEX_WAKE` (with tick-based timeouts). Wired `mlibc` `thread_entry.S` + `thread.cpp` (`pthread_create`, `pthread_join`, `pthread_mutex`, `pthread_cond`, per-thread `__thread` TLS).
- **True `MAP_SHARED` Memory (`VMM_FLAG_SHARED`):** Shared anonymous pages retain write permissions and shared physical refcounts across `fork()` without CoW splitting, and cross-process futexes work seamlessly over `MAP_SHARED` pages.
- **Unix Domain Stream Sockets (`61..67`):** Implemented `AF_UNIX` `SOCK_STREAM` (`SYS_SOCKET`, `SYS_BIND`, `SYS_LISTEN`, `SYS_ACCEPT`, `SYS_CONNECT`, `SYS_SOCKETPAIR`, `SYS_SHUTDOWN`) in `kernel/ipc/unix_sock.c` with bidirectional ring buffers and VFS path binding.
- **`SYS_POLL` (`68`):** Unified readiness polling across pipes, `AF_UNIX` sockets (listening & connected), `/dev/tty`, and regular files.

## Quick Setup & Test on Fedora 45 (Zero GCC Rebuild!)

```sh
./scripts/setup-toolchain.sh ~/Downloads/EagleOS-v0.9.0-9.2-source/eagleos
./toolchain/build-toolchain.sh --from=5
rm -f build/disk.img
make disk && make && make check && make run
```

Inside QEMU:

```sh
uname -a
abitest
mlibc_dyn
pthread_test
ipc_test
```
