# Build and validation status — EagleOS v0.9.0

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`) with zero warnings, zero unresolved symbols (`nm -u`), and zero SSE/x87 instructions (`objdump -d`). Includes VirtIO-blk + SATA AHCI storage, dynamic `ET_DYN`/`PT_INTERP` ELF64 loader, 69 syscalls (`0..68`), refcounted threads + futexes, `MAP_SHARED`, `AF_UNIX`, and `poll()`.
- **Native Ring 3 Userland:** `libeagle.a` and all 14 native binaries (including POSIX-seconds `/bin/sleep` and 13-suite `/bin/abitest`) compiled cleanly with `-Werror` and zero unresolved symbols.
- **Supervision & Dynamic Apps:** `eagled.c`, `eaglectl.c`, `pthread_test.c`, `ipc_test.c`, `mlibc_dyn.c`, and `libdemo.c` compiled cleanly with `-Wall -Wextra -Werror` and passed host integration tests.
- **Scripts & Ports:** All `ports/*.sh`, `scripts/*.sh`, and `toolchain/build-toolchain.sh` scripts passed `bash -n`, and all `toolchain/scripts/*.py` + `scripts/gen_font.py` passed `py_compile`.
