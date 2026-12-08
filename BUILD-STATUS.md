# Build and validation status — EagleOS v0.9.0 (Final Verified)

- **Kernel (`kernel.elf`):** Compiled cleanly in `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, zero unresolved symbols, zero SSE/x87). Verified live on QEMU `q35` with Limine UEFI, SATA AHCI (`/dev/sda` + `/dev/sdb` ext2 at `/mnt`), and non-blocking `vfs_read`/`vfs_write` offset locking.
- **Native Ring 3 Userland:** `libeagle.a` and all 14 native binaries (including POSIX-seconds `/bin/sleep` and 13/13 `/bin/abitest`) compiled cleanly with `-Werror` and verified on-target.
- **Dynamic Runtime & Concurrency:** Verified `/lib/ld.so`, `/lib/libc.so`, `$ORIGIN` RPATH (`mlibc_dyn` + `libdemo.so`), `pthread_test` (8000/8000 mutex + TLS), `ipc_test` (`MAP_SHARED` + `AF_UNIX` + `poll`), and PID 1 `/bin/eagled` live service start/stop (`eaglectl start|status|stop heartbeat`).
- **Dynamic Ports & Self-Hosting (`ports/`):** Verified dynamic `toybox` (118 KB), `lua` 5.4.7 (259 KB), `kilo` (25 KB), `dash` 0.5.12 (117 KB), and Tiny C Compiler `tcc` (304 KB) + native C SDK (`/mnt/usr/{include,lib}`) compiling and executing `/mnt/hello_native.c` natively on EagleOS v0.9.0.
