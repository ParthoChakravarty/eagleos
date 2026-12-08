# Build and validation status — EagleOS v0.11.0-11.1 (Phase 11.1)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, zero unresolved symbols, zero SSE/x87).
- **Bare-Metal Baseline:** Includes verified Intel `I219-LM` (`8086:15D7`) `D0` wake + PCH-safe reset, LAPIC PIT calibration fix, and Limine Normal / `Verbose -v` / `Safe -v noe1000e` menu without duplicate COM1 serial output.
- **Phase 11.1 Graphics & Input:** `/dev/fb0` (`FBIOGET_INFO`, `FBIOSET_MODE`, `VMM_FLAG_DEVICE` VRAM `mmap`), crash-safe console graphics handoff, shared i8042 PS/2 keyboard (`IRQ1`) + IntelliMouse (`IRQ12`) exposing `/dev/input/mouse0` and `/dev/input/kbd0`, `O_NONBLOCK` chardevs, and non-spinning `SYS_POLL`.
- **Userland:** `libeagle.a` + all 17 native Ring 3 binaries (including `/bin/fbdemo` and 17-suite `/bin/abitest`) compiled with `-Werror` and 0 unresolved symbols; all 9 dynamic `mlibc` C sources passed `-O2 -Wall -Wextra -Werror`.
