# EagleOS v0.9.0-9.4

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.9.0-9.4 (Phase 9.4 — SATA AHCI & `eagled` Declarative TOML Init)

- **SATA AHCI Block Driver (`kernel/drivers/ahci.c`):** Discovers PCI `01:06` (`prog_if=0x01`) AHCI controllers (covering QEMU `q35` ICH9 `8086:2922` and bare-metal Intel `8086:9D03`), executes AHCI 1.3.1 BIOS/OS handoff (`BOHC`), sets up 32-bit DMA command list / received FIS / PRDT bounce buffers, runs `IDENTIFY DEVICE` for 48-bit LBA capacity, implements `READ/WRITE DMA EXT`, and registers drives as `/dev/sda`, `/dev/sdb`, ... alongside `VirtIO-blk`.
- **Automatic Storage Discovery & `make run-ahci`:** `kernel/main.c` probes both `VirtIO-blk` and `AHCI` and mounts the first block device containing a valid `ext2` superblock at `/mnt`. Run `make run-ahci` to boot QEMU `q35` using the AHCI controller instead of VirtIO.
- **Declarative TOML Init `eagled` + `eaglectl`:** Dynamic PID 1 supervisor (`/bin/eagled`) reading `/etc/eagled.toml` (`[[service]]` units with `exec`, `args`, `after`, `restart`, `tty`, `env`, `autostart`), exposing live control over `/run/eagled.sock` (`eaglectl status|start|stop|restart|reload|reboot|poweroff`), with automatic fallback to `/bin/init`.
- **Complete Dynamic Runtime Staging:** `./toolchain/build-toolchain.sh --from=5` stages `ld.so`, `libc.so`, and all `mlibc` stub shared libraries (`libpthread.so`, `libm.so`, `libdl.so`, `librt.so`, `libutil.so`, `libresolv.so`, `libssp.so`) into `initramfs/lib/` and builds `/bin/eagled` + `/bin/eaglectl`.

## Setup & Test on Fedora 45

```sh
./scripts/setup-toolchain.sh ~/Downloads/EagleOS-v0.9.0-9.3-source/eagleos
./toolchain/build-toolchain.sh --from=5
rm -f build/disk.img
make disk && make && make check

# Test VirtIO-blk boot (default):
make run

# Test SATA AHCI (ICH9 8086:2922) boot:
make run-ahci
```

Inside QEMU:

```sh
uname -a
eaglectl status
eaglectl start heartbeat
eaglectl status
eaglectl stop heartbeat
abitest
pthread_test
ipc_test
```
