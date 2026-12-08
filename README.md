# EagleOS v0.8.0

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.8.0

- **`mlibc` Kernel ABI (45 Syscalls):** `IA32_FS_BASE` TLS (`SYS_TCB_SET`), CMOS RTC wall/monotonic clocks (`SYS_CLOCK_GETTIME`, `/bin/date`), `fstat`, `fcntl`/`O_CLOEXEC`, `getdents`, `uname`, `access`, `isatty`, `getuid`/`getgid`, `mprotect`, and 6-arg file-backed `mmap`.
- **Automated `x86_64-eagleos` Cross-Toolchain:** `./toolchain/build-toolchain.sh` builds Binutils 2.43.1, GCC 14.4.0 (`c,c++` + `libgcc`), static `mlibc` 5.0.0 (`sysdeps/eagleos/`), and compiles standard C11 `userland/examples/mlibc_hello.c`.
- **Automatic Display Resolution:** `limine.conf` auto-detects native UEFI GOP on real laptops (`1366x768`), while `make run` configures QEMU's virtual display to `800x600` EDID with `zoom-to-fit=on`.
- **Ring 3 ABI Self-Tests (`/bin/abitest`):** Verifies TLS across `sleep`/`fork`, `O_CLOEXEC` across `execve`, RTC/monotonic clocks, `getdents`, `isatty`, file-backed `mmap`, and `mprotect`.

## Build & Run on Fedora 45

```sh
make clean
make
make check
make run
```

## Build the `x86_64-eagleos` Cross-Toolchain & `mlibc`

```sh
sudo dnf install gcc gcc-c++ make bison flex texinfo gmp-devel mpfr-devel libmpc-devel \
    meson ninja-build python3 git curl xz
make toolchain
make clean && make && make run
```

Then run `mlibc_hello` inside EagleOS!
