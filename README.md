# EagleOS 0.2.0 — tiny Linux, source-first

EagleOS is a very small x86_64 Linux system built from the upstream Linux
kernel and a Buildroot-generated BusyBox userspace. It is intentionally a
command-line OS: no Debian rootfs, no systemd, no Bash, no desktop environment,
no GCC toolchain in the target image, and no package manager yet.

The image contains:

- Linux **7.3.7** with an EFI stub and a compact hardware profile for QEMU and
your Dell Latitude 7290.
- BusyBox `init` and the BusyBox `ash` shell, with common Unix command applets.
- **Nano** text editor.
- **Fastfetch 2.72.0**, built with optional desktop/GPU/database integrations
  disabled, plus an EagleOS ASCII logo and a custom config.
- Intel UHD 620 i915 firmware, Intel 8265 WLAN firmware, and built-in drivers.

Fastfetch runs once during boot on the available text consoles and again when
an interactive shell logs in. Run `eagleos-info` any time to show it again.

## Boot design

This first version uses the Linux kernel's **UEFI EFI-stub** directly. It does
not use GRUB or systemd. Buildroot creates a root filesystem as a compressed
CPIO archive; Buildroot then embeds it into the kernel as an initramfs. The
post-image script creates a small GPT disk with one FAT32 EFI System Partition
and places the kernel at:

```text
EFI/BOOT/BOOTX64.EFI
```

That is the standard x86_64 removable-media UEFI fallback path. The OS runs
from RAM, so changes made inside EagleOS do not persist after reboot in this
first live image. Keep important files on a separate mounted drive until a
persistent root filesystem is added in a later version.

## Build on Fedora

The build is containerized to avoid installing the cross-build dependencies
on Fedora. Install Podman (recommended) and QEMU/OVMF:

```sh
sudo dnf install podman qemu-system-x86-core edk2-ovmf
```

From the extracted project directory:

```sh
JOBS=2 ./build.sh
```

Buildroot **2026.08.2**, Linux **7.3.7**, and Fastfetch **2.72.0** are pinned in
the source configuration. Their sources are downloaded into `.cache/`; build
output is stored in `out/buildroot-output/`.

The build may consume several GB of disk space for source archives and
intermediate objects. On an 8 GB laptop, start with `JOBS=2`; increase it only
if memory pressure remains low.

Expected image:

```text
out/buildroot-output/images/eagleos-0.2.0-x86_64-uefi.img
```

## Run in QEMU (UEFI)

On Fedora:

```sh
./run.sh
```

You can also use `make build`, `make run`, `make menuconfig`, and `make clean`.
Set `QEMU_DISPLAY=gtk` to open a QEMU display window as well as the serial
console; by default the test is serial-only. The QEMU script also attaches a
VirtIO VGA device so the corresponding kernel display driver is available.

The QEMU script locates OVMF firmware, starts a q35 machine with an AHCI disk
and VirtIO networking, and attaches the guest serial console to your terminal.
The kernel has a built-in command line that enables both tty0 and ttyS0, so the
same image shows its Fastfetch splash on the Dell display and in QEMU serial output.

## Boot on the Dell Latitude 7290

1. Build the image and use a USB drive with at least 130 MiB available. A small
   USB drive is enough; the image is 130 MiB.
2. Check `lsblk` and identify the whole USB device (for example `/dev/sdb`).
3. Run `sudo ./scripts/flash-usb.sh /dev/sdX`, replacing `/dev/sdX` with the
   correct whole USB device. The script only accepts removable/USB devices,
   refuses mounted partitions, shows the model and size, and requires an exact
   confirmation before erasing it.
4. Reboot, press **F12**, and select the UEFI USB device.
5. Disable Secure Boot for this unsigned development build. Do not change the
   internal disk partition table; EagleOS is booted from USB.

## First login

```text
username: root
password: eagleos
```

Change the password after login with `passwd`. The default is only for this
prototype and should not be reused for a network-exposed system.

Useful commands:

```sh
fastfetch             # show system information and EagleOS logo
eagleos-info          # same, using the shipped EagleOS config
nano file.txt         # edit a text file
uname -a              # kernel information
cat /etc/os-release   # EagleOS release information
ip link               # list network interfaces
udhcpc -i eth0        # request DHCP on a named Ethernet interface
mount                 # show mounted filesystems
```

BusyBox provides the shell and most basic utilities. This image does not yet
include GCC, Bash, Git, a package manager, Wi-Fi connection tools, SSH, or a
persistent writable root filesystem. Those can be added deliberately in
later releases instead of making this first image large.

## Source layout

```text
EagleOS-0.2.0/
├── board/eagleos/              # Linux fragment, rootfs overlay, image scripts
├── configs/eagleos_defconfig   # complete Buildroot configuration
├── package/eagleos-fastfetch/ # Buildroot package for Fastfetch
├── scripts/                   # build, UEFI image, QEMU, USB tools
├── run.sh                     # start QEMU/OVMF
├── Makefile                   # make build/run/menuconfig/clean
├── Containerfile              # reproducible host build environment
├── build.sh                   # Podman/Docker entry point
├── Config.in / external.mk    # Buildroot external tree
└── README.md
```

Run a quick static source check (no downloads required):

```sh
./scripts/check-source.sh
```

To adjust the Buildroot configuration after the first build:

```sh
./scripts/menuconfig.sh
```

The saved configuration is in `out/buildroot-output/.config`. To preserve
intentional configuration changes in the project, export them with Buildroot's
`make savedefconfig` and update `configs/eagleos_defconfig`.

## Scope and testing status

This is a real source project, not a prebuilt disk image. It fetches upstream
source and compiles Linux, BusyBox, Nano and Fastfetch when `./build.sh` is run.
The current environment cannot download/build upstream sources or run QEMU, so
the image has **not** been compiled or boot-tested in this session. The source
files and shell scripts are included; the first build must be validated on
Fedora, then tested in QEMU before writing it to a physical USB drive.

## Licensing

EagleOS-specific scripts, configuration and branding are MIT-licensed. Linux,
Buildroot, BusyBox, Nano, Fastfetch and firmware remain under their respective
upstream licenses; see their source trees and `LICENSE` files after download.
