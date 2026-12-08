# EagleOS v0.19.0-19.1

EagleOS is an independent, freestanding **x86-64 Unix-like operating system** written from scratch in C and assembly, targeting POSIX.1-2024 source compatibility (`mlibc` + dynamic `ld.so`) with a frosted-glass graphical desktop (`eagledm`) and bare-metal laptop hardware support.

## Key Capabilities (`v0.19.0-19.1`)

- **Unix98 PTYs & TUI Desktop Terminal:** `/dev/ptmx` + `/dev/pts/0..7` pseudoterminals with full line discipline (`ICANON`, `ECHO`, `ISIG`, `ICRNL`, `OPOST/ONLCR`, `VMIN`/`VTIME`), `TIOCSWINSZ` → `SIGWINCH`, and VT100/ANSI cursor addressing in `Terminal.app` (supports `kilo`, `dash`, `lua`, and `sh` job control).
- **`/proc` Virtual Filesystem:** Dynamic `/proc/version`, `/proc/uptime`, `/proc/meminfo`, `/proc/cpuinfo`, `/proc/mounts`, `/proc/filesystems`, `/proc/devices`, `/proc/stat`, `/proc/self`, and `/proc/<pid>/{status,cmdline,stat}` powering `SysMon.app` and CLI inspection.
- **Intel HDA Audio & Realtek ALC3246:** 256-entry CORB/RIRB transport, 64 KiB cyclic BDL DMA (`48 kHz` 16-bit stereo), `/dev/audio`, `/bin/play` (WAV + synth), and `Settings.app` sound controls.
- **USB 3.0 xHCI, Hubs, & Runtime Hot-Plugging:** USB HID Keyboard/Mouse, USB Mass Storage (BOT/SCSI), USB 2.0/3.0 Hubs, automatic `ext2`/`FAT32` mounting, and safe `vfs_umount` / `eject`.
- **Bare-Metal Laptop Stack:** UEFI single-stick GPT + `ext2` USB boot, IOAPIC-driven Intel LPSS I2C-HID Precision Touchpad, Intel `e1000e` Ethernet + IPv4/UDP/TCP/DHCP/DNS, SATA AHCI, and `IA32_PAT` Write-Combining graphics.
- **Graphical Desktop & Native Self-Hosting:** `eagledm` dirty-rect compositor, `/lib/libeagleui.so` TrueType toolkit, `Terminal.app`, `Files.app`, `Notes.app` (with `tcc` Build/Run), `Settings.app`, `SysMon.app`, and `FontView.app`.

## Quick Start on Fedora Linux

### 1. Install Build & Emulation Dependencies

```bash
sudo dnf install gcc gcc-c++ make bison flex texinfo gmp-devel mpfr-devel libmpc-devel \
    meson ninja-build python3 git curl xz e2fsprogs xorriso qemu-system-x86 edk2-ovmf
```

### 2. Build the `x86_64-eagleos` Cross-Toolchain & `mlibc`

```bash
./toolchain/build-toolchain.sh
```

*(Upgrading from an earlier EagleOS directory? Reuse your existing relocatable toolchain instantly:)*
```bash
./scripts/setup-toolchain.sh /path/to/previous/eagleos
./toolchain/build-toolchain.sh --from=5
```

### 3. Build Dynamic CLI Ports (`toybox`, `dash`, `lua`, `kilo`, `tcc` + C SDK)

```bash
make ports
```

### 4. Build Kernel, Disk/USB Images, & Boot in QEMU

```bash
make repo
make && make check && make run-audio
```

Available QEMU targets: `make run` (VirtIO), `make run-ahci` (SATA AHCI), `make run-e1000e`, `make run-xhci`, `make run-usb`, `make run-hub`, and `make run-audio` (PipeWire/PulseAudio Intel HDA).

## Bare-Metal USB Flash

```bash
make usb-img
lsblk -d -o NAME,SIZE,MODEL,TRAN
sudo umount /dev/sdX* 2>/dev/null || true
sudo dd if=build/eagleos-0.19.0-19.1-usb.img of=/dev/sdX bs=4M status=progress conv=fsync
sync
```
