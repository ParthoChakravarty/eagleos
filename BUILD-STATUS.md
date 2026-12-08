# Build and validation status — EagleOS v0.11.1 (macOS Visual Polish & Window Ergonomics)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, 53 objects, 0 unresolved, 0 SSE/x87).
- **Shared GUI Toolkit (`/lib/libeagleui.so`):** Analytical AA rounded corners, 2-pass separable frosted-glass blur (`ui_blur_rect`), draggable scrollbars, runtime TrueType rendering, and transparent `WM_MSG_RESIZE` `/dev/shm` remapping.
- **Desktop & Native Apps:** `eagledm` (frosted Top Panel + Icon Dock + live resize + true maximize/restore), `Terminal.app` (resizable cols/rows + draggable scrollbar + PgUp/PgDn), `Files.app` (full keyboard nav + resizable layout + draggable scrollbar), `sysmon`, `fontview`, `guihello`, and `helloapp` all compiled and linked with `-O2 -Wall -Wextra -Werror`.
