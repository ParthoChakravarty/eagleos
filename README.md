# EagleOS v0.9.0-9.2

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.9.0-9.2 (Phase 9.2 — Dynamic Linking `ld.so`, PIE, & Relocatable GCC)

- **Kernel Dynamic ELF64 Loader (`kernel/core/elf.c`):** Supports `ET_EXEC`, `ET_DYN` (PIE loaded at `0x400000`), `PT_INTERP` (`/lib/ld.so` loaded at `0x40000000`), and `AT_BASE` alongside `AT_PHDR`/`AT_ENTRY`/`AT_EXECFN`. Hardened non-FIXED `process_mmap()` allocations so dynamic DSO reservations never overlap.
- **Standalone `ld.so` + Shared `libc.so`:** Moved `sys_read`, `sys_seek`, `sys_close`, and `sys_stat` into the RTLD-visible `mlibc` sysdeps, added RIP-relative `crt0.S`/`Scrt0.S`, enabled `MLIBC_MAP_DSO_SEGMENTS` + `MLIBC_MMAP_ALLOCATE_DSO` + `MLIBC_MAP_FILE_WINDOWS`, and configured default library search paths `["/lib", "/usr/lib", "/mnt/lib"]`.
- **Relocatable Shared-Capable Cross-Toolchain:** Moved `SYSROOT="${PREFIX}/sysroot"` (activating GCC's built-in relative sysroot relocation), added `--enable-initfini-array`, `crtbeginS.o`/`crtendS.o`/`crtbeginT.o`, and `-dynamic-linker /lib/ld.so`, and switched `mlibc` to `-Ddefault_library=both` (supporting both `-static` and dynamic PIE binaries).
- **End-to-End `$ORIGIN` RPATH Verification:** Step 5 stages stripped `/lib/ld.so` and `/lib/libc.so` into `initramfs/lib/` and compiles `userland/examples/libdemo.c` + `userland/examples/mlibc_dyn.c` (`-fPIE -pie -Wl,-rpath,'$ORIGIN'`) into `diskfs/bin/` (`/mnt/bin/mlibc_dyn` + `/mnt/bin/libdemo.so`).

## One-Time Phase 9.2 Rebuild on Fedora 45

```sh
./scripts/setup-toolchain.sh --reuse-sources ~/Downloads/EagleOS-v0.9.0-9.1B-source/eagleos
./toolchain/build-toolchain.sh --from=1
make disk && make && make check && make run
```

Inside QEMU:

```sh
uname -a
abitest
mlibc_hello
mlibc_dyn
```
