# EagleOS v0.9.0-9.1B

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.9.0-9.1B (Phase 9.1 Complete — Full Kernel POSIX ABI)

- **Native Kernel `*at()` Syscalls (`47..52`):** Implemented `SYS_OPENAT`, `SYS_FSTATAT` (with `AT_EMPTY_PATH`), `SYS_MKDIRAT`, `SYS_UNLINKAT` (`AT_REMOVEDIR`), `SYS_FACCESSAT`, and `SYS_RENAMEAT` using mount-crossing vnode resolution (`step_vnode`). Open directory FDs survive `rename()` and cross `/` <-> `/mnt` mount boundaries cleanly. Completely retired the userspace `eagleos_fd_paths` shim in `mlibc`.
- **Real Kernel Signal Masks (`SYS_SIGPROCMASK`, `53`):** Upgraded per-thread signal sets to 64-bit Linux/mlibc-compatible bitmasks (`pending_signals`, `ignored_signals`, `blocked_signals`), enforcing POSIX masked-signal deferral, immediate delivery on unblock, `fork`/`execve` mask inheritance, and uncatchable `SIGKILL`/`SIGSTOP`.
- **Process Groups & Job Control (`SYS_SETPGID` `54`, `SYS_GETPGID` `55`):** Added per-process `pgid`, process-group signaling in `SYS_KILL` (`pid == 0`, `pid < -1`, `pid == -1`, `sig == 0` probe), foreground pipeline process groups in `/bin/sh`, and process-group `Ctrl+C` (`SIGINT`) delivery in `console.c`.
- **Phase 9.1A Foundations Included:** Clean 3-arg `SYS_EXECVE(path, argv, envp)`, `ELF_MAX_ARGS = 64` / `ELF_MAX_ENVS = 64`, `VFS_MAX_FDS = 64`, `SYS_FTRUNCATE` (`45`), `SYS_RENAME` (`46`), and `scripts/setup-toolchain.sh`.

## Quick Start After Extracting on Fedora 45

```sh
./scripts/setup-toolchain.sh ../EagleOS-v0.9.0-9.1A-source/eagleos
./toolchain/build-toolchain.sh --from=5
make disk && make && make check && make run
```
