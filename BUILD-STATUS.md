# Build and validation status

EagleOS v0.9.0-9.3 (kernel + `libeagle.a` + 14 Ring 3 ELF64 binaries, 69
syscalls `0..68`, dynamic `ld.so`, `pthreads` + futexes, `MAP_SHARED`,
`AF_UNIX` sockets, and `poll()`) compiled cleanly in both `debug` and `release`
modes with GCC (`-Wall -Wextra -Wshadow -Wconversion -Werror`) producing zero
warnings, zero unresolved symbols, and zero SSE/x87 instructions in `kernel.elf`.

All four `mlibc` sysdep configurations (`static-libc`, `static-rtld`,
`shared-libc`, and `shared-rtld`, plus `thread.cpp` and `thread_entry.S`)
compiled cleanly with `g++ -std=c++20 -Wall -Wextra -Werror`. Host tests
verified `pthread_test.c`, `ipc_test.c`, and kernel `unix_sock.c` + `pipe.c` +
`vfs_poll_fd()`.
