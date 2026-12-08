# Build and validation status — EagleOS v0.16.0 (USB Hot-Plugging, USB Hubs, & vfs_umount/eject)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, 64 objects, 0 unresolved, 0 SSE/x87). Includes `vfs_umount()`, `SYS_UMOUNT`, `blkdev_unregister()`, `part_remove_children()`, `usb_hub.c`, `usb_hotplug.c`, and xHCI Route String / TT / Disable Slot support.
- **Unit Tests:** Verified `blkdev_register`/`blkdev_unregister` + `removed -> -ENODEV` protection, `part_scan_device` + `part_remove_children` hot-unplug lifecycle, and `vfs_mount` + `vfs_umount` + `vfs_umount_by_device_prefix` busy/force semantics.
- **Userland & Desktop:** `libeagle.a`, all 17 native binaries (`sh` with `umount`/`eject`), `libeagleui.so` (`ui_umount_path`), and all 10 dynamically linked GUI apps (`Files.app` Eject button, `Notes.app`, `Settings.app`, `eagledm`) passed `-Werror`.
