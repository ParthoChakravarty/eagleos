# EagleOS `x86_64-eagleos` Cross-Toolchain & `mlibc`

This directory builds a complete OS-specific cross-toolchain (`x86_64-eagleos-gcc`,
`x86_64-eagleos-g++`, `x86_64-eagleos-ld`, `libgcc`, and static `mlibc`) targeting
EagleOS's native v0.9.0-9.1B POSIX syscall ABI.

## Fedora 45 Prerequisites

```sh
sudo dnf install gcc gcc-c++ make bison flex texinfo gmp-devel mpfr-devel libmpc-devel \
    meson ninja-build python3 git curl xz
```

## Build Everything

```sh
./toolchain/build-toolchain.sh
```

To resume from a specific stage (1=fetch/patch, 2=binutils, 3=mlibc headers,
4=gcc+libgcc, 5=static mlibc + `mlibc_hello`):

```sh
./toolchain/build-toolchain.sh --from=4
```

Once complete, `./toolchain/build-toolchain.sh` compiles `userland/examples/mlibc_hello.c`
with `x86_64-eagleos-gcc` into `initramfs/bin/mlibc_hello`. Run `make clean && make && make run`
and execute `mlibc_hello` inside EagleOS to verify standard `<stdio.h>`, `malloc`, `fopen`,
`opendir`/`readdir`, `clock_gettime`, `uname`, and `fork`/`waitpid`.
