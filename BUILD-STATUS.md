# Build and validation status — EagleOS v0.17.1 (Verified Intel HDA Audio & USB Fixes)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, 65 objects, 0 unresolved, 0 SSE/x87). Includes all verified HDA fixes (`RIRBCTL=0x03`, `WCAPS` bits 3/2 amp detection, OutAmp-guarded pin unmute, 4096B `LPIB` cushion) and the USB boot-storage FAT32 filter fix.
- **Audio & Unit Tests:** Verified audible playback in QEMU (PipeWire `hda-duplex`, CLI `play` + `eagledm`), ALC3246 `0x57` amp-step mapping, `diskfs/chime.wav` RIFF/WAVE framing, and `vfs_umount`/`blkdev_unregister` lifecycle.
- **Userland & Desktop:** `libeagle.a`, all 17 native binaries (`sh` with `audio`, `lsblk`, `umount`, `eject`), `/bin/play`, `libeagleui.so`, and all 10 dynamically linked GUI apps compiled cleanly with `-Werror`.
