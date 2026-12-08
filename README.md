# EagleOS

**EagleOS** is a 64-bit (`x86-64`), POSIX-oriented, Unix-like operating system built from scratch in C and assembly, capable of booting and running natively on bare-metal UEFI hardware as well as QEMU.

## Highlights

- **64-bit Kernel & Core Subsystems:** Limine UEFI boot protocol, physical/virtual memory managers (`O(1)` refcounted PMM, 4-level paging, COW `fork`), preemptive LAPIC timer scheduler, `SYSCALL`/`SYSRET`, IPC pipes & Unix domain sockets, and a full TCP/IPv4/UDP/ICMP/ARP networking stack.
- **Storage & Filesystems:** Writable `ramfs`, `devfs`, `shmfs`, persistent read/write **`ext2`** root (`/mnt`), read/write **`FAT32` + VFAT Long File Names (LFN)** for external USB drives (`/usb`), MBR/GPT partition scanning, and safe `vfs_umount` / `eject`.
- **Hardware Drivers (Bare-Metal Verified on Dell / Intel Sunrise Point-LP):**
  - **USB 3.0 xHCI (`8086:9D2F`):** BIOS-to-OS handoff, USB Hubs, runtime hot-plugging, USB HID keyboard (with typematic repeat) & mouse, and USB Mass Storage (BOT/SCSI).
  - **Intel HDA Audio (`8086:9D71`):** CORB/RIRB DMA, Realtek ALC3246 codec graph walking, `/dev/audio` (`48 kHz` 16-bit stereo), automatic speaker/headphone jack switching, and `/bin/play` (WAV & synth).
  - **Input & Network:** Intel LPSS I2C + I2C-HID Precision Touchpad, PS/2 keyboard & IntelliMouse, Intel `e1000e` Ethernet, SATA AHCI, and VirtIO block/net.
- **Self-Hosting Desktop & Userland:**
  - **`eagledm`:** Shared-memory compositing desktop environment with `libeagleui.so`, `Terminal.app`, `Files.app`, `Notes.app` (with built-in `Build C` / `Run`), `Settings.app`, and `SysMon.app`.
  - **Native Toolchain & Ports:** Custom `x86_64-eagleos-gcc` + `mlibc` cross-compiler and ports for `toybox`, `dash`, `tcc`, `lua`, `kilo`, and `freetype`—allowing you to compile and run native C/GUI apps directly inside EagleOS.

---

## Building from Source on Fedora

Because the cross-compiler, sysroot, and third-party ports are several gigabytes when compiled, they are excluded from Git and built locally from source using the included scripts.

### 1. Clone the Repository

```bash
git clone https://github.com/<your-username>/eagleos.git
cd eagleos
```

### 2. Install Required Fedora Packages

```bash
sudo dnf install -y \
  gcc gcc-c++ make bison flex gmp-devel mpfr-devel libmpc-devel texinfo \
  meson ninja-build python3 git curl wget tar xz bzip2 patch \
  e2fsprogs xorriso mtools \
  qemu-system-x86 edk2-ovmf
```

### 3. Build the Cross-Compiler Toolchain & `mlibc`

This downloads and builds `binutils`, `gcc` (`x86_64-eagleos-gcc`), `mlibc`, `libeagleui.so`, and the native EagleOS desktop applications:

```bash
./toolchain/build-toolchain.sh
```

> **Tip:** Subsequent rebuilds of userland/GUI apps only need `./toolchain/build-toolchain.sh --from=5`.

### 4. Download & Build Third-Party Command-Line Ports

Use the included ports builder to download and cross-compile `toybox`, `dash`, `kilo`, `lua`, `tcc`, and `freetype` into `initramfs/` and `diskfs/`:

```bash
./ports/build-ports.sh
```

Stage the native `libeagleui` SDK headers and shared library into `diskfs/usr/` so `tcc` can compile GUI apps inside EagleOS:

```bash
mkdir -p diskfs/usr/include/eagleos diskfs/usr/lib
cp -f include/eagleos/{syscall.h,wm.h,ui.h} diskfs/usr/include/eagleos/
cp -f initramfs/lib/libeagleui.so diskfs/usr/lib/libeagleui.so
```

### 5. Build the Kernel, Package Repo, & Verify

```bash
make repo
make && make check
```

---

## Running in QEMU

EagleOS includes several ready-to-use QEMU targets:

| Command | Description |
|---|---|
| `make run-audio` | Boot single-stick UEFI GPT USB image with Intel HDA audio (`pipewire`) and an external FAT32 USB stick. |
| `make run-hub` | Boot with a simulated USB Hub (`usb-kbd`, `usb-mouse`, and FAT32 stick attached behind the hub) for testing hot-plugging. |
| `make run-usb` | Boot single-stick UEFI GPT USB image + external FAT32 stick over xHCI. |

> If your host uses PulseAudio or ALSA instead of PipeWire, override the audio backend:
> ```bash
> make run-audio QEMU_AUDIO_DRIVER=pa
> ```

Inside EagleOS, try:

```sh
lsblk
usb
audio
play --chime
play /mnt/chime.wav
eagledm --demo
```

---

## Flashing to a USB Drive (Bare Metal)

1. Build the 80 MiB single-stick UEFI GPT (`EAGLE_ESP` FAT32 + `EAGLE_DISK` ext2) image:

   ```bash
   make usb-img
   ```

2. Identify your USB flash drive (`TRAN=usb`) and **double-check the device name** so you never overwrite your internal SSD:

   ```bash
   lsblk -d -o NAME,SIZE,MODEL,TRAN
   ```

3. Unmount any existing partitions and flash the image (replace `/dev/sdX` with your USB drive):

   ```bash
   sudo umount /dev/sdX* 2>/dev/null || true
   sudo dd if=build/eagleos-*-usb.img of=/dev/sdX bs=4M status=progress conv=fsync
   sync
   ```

4. Reboot, open your UEFI Boot Menu (e.g., `F12` on Dell), and boot from the USB drive. Safe-boot Limine entries (`noxhci`, `noi2chid`, `noaudio`) are available if you need to isolate a hardware driver.

---

## License

EagleOS is licensed under the **GNU General Public License v2.0** — see [LICENSE](LICENSE) for details. Third-party components (such as Limine and mlibc) retain their respective licenses; see [THIRD_PARTY.md](THIRD_PARTY.md).