# EagleOS v0.20.0

EagleOS is an independent, freestanding **x86-64 Unix-like multi-core operating system** written from scratch in C and assembly, targeting POSIX.1-2024 source compatibility (`mlibc` + dynamic `ld.so`) with a zero-flicker triple-buffered graphical desktop (`eagledm`), real-world HTTPS/TLS 1.3 networking, and bare-metal laptop hardware support.

## Key Capabilities (`v0.20.0`)

- **Real-World HTTPS/TLS 1.2 & 1.3, Kernel CSPRNG, & SNTP:** ChaCha20 + `RDSEED`/`RDRAND` kernel CSPRNG (`/dev/urandom`, `SYS_GETRANDOM`, `getentropy()`), RFC 4330 SNTPv4 `/bin/ntpdate` (`SYS_CLOCK_SETTIME`), `ports/mbedtls.sh` (`mbedTLS 3.6.6 LTS` + Mozilla CA bundle at `/etc/ssl/certs/ca-certificates.crt`), and HTTPS-capable `/bin/fetch` & `/bin/pkg`.
- **Full Parallel SMP Multi-Core Kernel:** Per-CPU `struct cpu_local`, per-CPU GDT/TSS/IST1 stacks, Limine MP AP bring-up, 100 Hz AP LAPIC timers, IRQ-safe IPI TLB shootdowns, lock-audited `ext2`/`fat32`/`xhci`/`mm` subsystems, and per-CPU FIFO scheduler runqueues with work-stealing and round-robin idle-CPU IPI balancing.
- **Zero-Flicker Triple-Buffered Desktop:** Wait-free 3-buffer `/dev/shm` mailbox (`eagledm` + `/lib/libeagleui.so`), runtime TrueType typography, `Terminal.app` (Unix98 PTY + VT100/ANSI TUI), `Files.app`, `Notes.app` (`tcc` Build/Run), `Settings.app`, `SysMon.app` (1 Hz `/proc` per-core bars), and `FontView.app`.
- **Hardware & Storage Stack:** Single-stick UEFI GPT + `ext2` USB boot, read/write `FAT32` + `ext2`, USB 3.0 xHCI + Hubs + runtime hot-plugging + `eject`, Intel HDA / Realtek ALC3246 audio (`/dev/audio`, `/bin/play`), IOAPIC-driven Intel LPSS I2C-HID Precision Touchpad, Intel `e1000e` Ethernet + IPv4/UDP/TCP/DHCP/DNS, and SATA AHCI.

## Quick Start on Fedora Linux

### 1. Install Build & Emulation Dependencies

```bash
sudo dnf install gcc gcc-c++ make bison flex texinfo gmp-devel mpfr-devel libmpc-devel \
    meson ninja-build python3 git curl xz bzip2 e2fsprogs xorriso qemu-system-x86 edk2-ovmf
```

### 2. Build (or Link) the `x86_64-eagleos` Cross-Toolchain & `mlibc`

```bash
./toolchain/build-toolchain.sh
```

*(Tip: Move `toolchain/prefix` once to `~/.local/eagleos-toolchain` so future releases link automatically with `./scripts/setup-toolchain.sh && ./toolchain/build-toolchain.sh --from=5`.)*

### 3. Build Dynamic Ports (including `mbedtls` for HTTPS/TLS 1.3)

```bash
make ports
# Or build mbedTLS + CA bundle + HTTPS fetch/pkg directly:
./ports/mbedtls.sh
```

### 4. Build Kernel, Images, & Boot 4-Core SMP in QEMU

```bash
make repo
make && make check && make run-smp
```

Inside EagleOS:
```sh
dhcpc
ntpdate
fetch -i -v https://example.com
abitest
eagledm --demo
```
