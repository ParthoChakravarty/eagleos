# Build and validation status — EagleOS v0.22.0 (PCIe NVMe, ACPI Power Telemetry, & USTAR Timestamps)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, 70 objects, 0 unresolved, 0 SSE/x87). Includes PCIe NVMe 1.x/2.0 driver (`kernel/drivers/nvme.c`), ACPI power telemetry (`FADT`/`ECDT`/AML HID scan + `/proc/power`), `power`/`nvme` sysctls, and USTAR `st_mtime` propagation.
- **Host Unit Tests:** Verified `mkbootusb.py --nvme-test` GPT+FAT32 `EAGLE_NVME` image generation, `part_scan_all` + `fat32_mount` read, `tarfs_unpack()` USTAR `mtime` propagation, and `/proc/power` formatting.
- **Userland, Toolchain & Ports:** `libeagle.a`, all 17 native binaries (`26`-suite `abitest`), `/bin/play`, `/bin/ntpdate`, `libeagleui.so`, all 10 GUI apps (with `eagledm` top-panel power badge), `patch_gcc.py`, `build-toolchain.sh`, and `ports/quickjs.sh` passed `-Werror` and syntax checks.
