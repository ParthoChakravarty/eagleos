# Build and validation status

EagleOS v0.9.0-9.1B (kernel + `libeagle.a` + 14 Ring 3 ELF64 binaries, 56
syscalls `0..55`) was compiled cleanly in both `debug` and `release` modes with
GCC (`-Wall -Wextra -Wshadow -Wconversion -Werror`) producing zero warnings,
zero unresolved symbols, and zero SSE/x87 instructions in `kernel.elf`.

Host-side integration tests exercised mount-crossing `*at()` syscalls
(`vfs_openat`, `vfs_fstatat`, `vfs_mkdirat`, `vfs_unlinkat`, `vfs_faccessat`,
`vfs_renameat`, open directory FD surviving `rename()`, cross-mount `..` hop,
cycle detection across `dirfd`s, and `vfs_ftruncate()`) on both `ramfs` and
real `1024 B` / `4096 B` `mkfs.ext2` images verified clean with
`/usr/sbin/e2fsck -fn`.

Static `mlibc` sysdeps (`entry.cpp` + `generic.cpp` in both `libc` and `rtld`
modes, with `eagleos_fd_paths` retired) compiled cleanly with
`g++ -std=c++20 -Wall -Wextra -Werror`.
