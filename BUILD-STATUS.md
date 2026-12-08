# Build and validation status — EagleOS v0.15.0 (Self-Hosting Desktop Suite & Native GUI SDK)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, 62 objects, 0 unresolved, 0 SSE/x87). Includes `SYSCTL_LSBLK`, `/dev/input/mouse0` touchpad runtime config ioctls (`EAGLEOS_TP_GET_CFG`/`EAGLEOS_TP_SET_CFG`), and USB HID typematic key auto-repeat.
- **Desktop & Native Apps:** `libeagleui.so`, all 9 dynamically linked GUI apps (`eagledm`, `terminal`, `files`, `notes`, `settings`, `sysmon`, `guihello`, `fontview`, `helloapp`), plus `/mnt/hello_gui.c` starter template compiled cleanly with `-O2 -Wall -Wextra -Werror`.
- **Shell & Unit Tests:** `sh` (`lsblk`, quote-aware Tab completion, backslash escaping) and touchpad runtime configuration unit tests passed 100%.
