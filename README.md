# EagleOS v0.20.0-20.1

EagleOS is an independent, freestanding **x86-64 Unix-like multi-core operating system** written from scratch in C and assembly, targeting POSIX.1-2024 source compatibility (`mlibc` + dynamic `ld.so`) with a frosted-glass graphical desktop (`eagledm`) and bare-metal laptop hardware support.

## Key Capabilities (`v0.20.0-20.1`)

- **Full Parallel SMP Multi-Core Kernel:** Per-CPU `struct cpu_local` (`IA32_GS_BASE`/`SWAPGS`), per-CPU GDT/TSS/IST1 stacks, Limine MP AP bring-up, 100 Hz AP LAPIC timers, IRQ-safe synchronous IPI TLB shootdowns, yield-friendly `ext2`/`fat32`/`xhci`/`mm` locks, and **per-CPU FIFO scheduler runqueues with work-stealing** and reschedule IPIs.
- **Unix98 PTYs & TUI Desktop Terminal:** `/dev/ptmx` + `/dev/pts/0..7` pseudoterminals with full line discipline (`ICANON`, `ECHO`, `ISIG`, `ICRNL`, `OPOST/ONLCR`, `VMIN`/`VTIME`), `TIOCSWINSZ` → `SIGWINCH`, and VT100/ANSI cursor addressing in `Terminal.app` (supports `kilo`, `dash`, `lua`, and `sh` job control).
- **`/proc` Virtual Filesystem & Live SMP `SysMon.app`:** Dynamic `/proc/{version,uptime,meminfo,cpuinfo,mounts,filesystems,devices,stat,self,<pid>/*}` with per-core `busy`/`idle` tick accounting driving live per-core utilization bars in `SysMon.app`.
- **Intel HDA Audio & Realtek ALC3246:** 256-entry CORB/RIRB transport, 64 KiB cyclic BDL DMA (`48 kHz` 16-bit stereo), `/dev/audio`, `/bin/play`, and `Settings.app` audio routing.
- **USB 3.0 xHCI, Hubs, & Runtime Hot-Plugging:** USB HID Keyboard/Mouse, USB Mass Storage (BOT/SCSI), USB 2.0/3.0 Hubs, automatic `ext2`/`FAT32` mounting, and safe `vfs_umount` / `eject`.
- **Bare-Metal Laptop Stack & Graphical Desktop:** Single-stick UEFI GPT + `ext2` USB boot, IOAPIC-driven Intel LPSS I2C-HID Precision Touchpad, Intel `e1000e` Ethernet + IPv4/UDP/TCP/DHCP/DNS, SATA AHCI, `IA32_PAT` Write-Combining graphics, `eagledm` dirty-rect compositor, `/lib/libeagleui.so` TrueType toolkit, `Terminal.app`, `Files.app`, `Notes.app` (with `tcc` Build/Run), `Settings.app`, `SysMon.app`, and `FontView.app`.

## Quick Start on Fedora Linux

### 1. Install Build & Emulation Dependencies

```bash
sudo dnf install gcc gcc-c++ make bison flex texinfo gmp-devel mpfr-devel libmpc-devel \
    meson ninja-build python3 git curl xz e2fsprogs xorriso qemu-system-x86 edk2-ovmf
```

### 2. Build (or Link) the `x86_64-eagleos` Cross-Toolchain & `mlibc`

```bash
./toolchain/build-toolchain.sh
```

*(Tip: Move `toolchain/prefix` once to `~/.local/eagleos-toolchain` so future releases link automatically with `./scripts/setup-toolchain.sh && ./toolchain/build-toolchain.sh --from=5`.)*

### 3. Build Dynamic CLI Ports (`toybox`, `dash`, `lua`, `kilo`, `tcc` + C SDK)

```bash
make ports
```

### 4. Build Kernel, Disk/USB Images, & Boot 4-Core SMP in QEMU

```bash
make repo
make && make check && make run-smp
```

## Bare-Metal USB Flash

```bash
make usb-img
lsblk -d -o NAME,SIZE,MODEL,TRAN
sudo umount /dev/sdX* 2>/dev/null || true
sudo dd if=build/eagleos-0.20.0-20.1-usb.img of=/dev/sdX bs=4M status=progress conv=fsync
sync
```
