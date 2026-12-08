# Build and validation status — EagleOS v0.17.0 (Intel HDA Audio & Realtek ALC3246)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, 65 objects, 0 unresolved, 0 SSE/x87). Includes Intel HDA driver (`hda.c`, CORB/RIRB, ALC3246 + QEMU graph walker, 64 KiB cyclic BDL ring, HP jack sense), `/dev/audio` ioctls, and `SYSCTL_AUDIOINFO`.
- **Unit Tests:** Verified `hda_volume_to_amp_step()` mapping (0..100% -> 0..0x57 ALC3246 steps) and `/bin/play` RIFF/WAVE header parsing against generated `diskfs/chime.wav`.
- **Userland & Desktop:** `libeagle.a`, all 17 native binaries (`audio` in `sh`), `/bin/play`, `libeagleui.so`, and all 10 dynamically linked GUI apps (including `Settings.app` Audio card & `Files.app` `.wav` playback) passed `-Werror`.
