# EagleOS Architecture (v0.7.0)

## Storage Stack (`PCI -> VirtIO-blk -> blkdev -> ext2 -> VFS`)

- **PCI (`kernel/drivers/pci.c`):** Enumerates buses `0..255` via Configuration Mechanism #1 (`0xCF8`/`0xCFC`), records BARs/classes/IRQs, and enables PCI Bus Mastering + I/O/Memory decoding.
- **VirtIO-blk (`kernel/drivers/virtio_blk.c`):** Drives VirtIO PCI `0x1AF4:0x1001` via BAR0 I/O registers using physically contiguous low-32 DMA virtqueues and a 4 KiB DMA bounce buffer (`pmm_alloc_contiguous_low32()`), exposing `/dev/vda` through `kernel/drivers/blkdev.c`.
- **VFS Mount Table (`kernel/fs/vfs.c`):** Supports up to 8 concurrent mounts resolved via longest-prefix matching (`/` RAMFS, `/dev` devfs, `/mnt` ext2), enforces `-EXDEV` on cross-mount `vfs_link()`, and blocks `rmdir` on active mountpoints (`-EBUSY`).
- **Read/Write `ext2` (`kernel/fs/ext2.c`):** Supports 1/2/4 KiB blocks, dynamic revision inodes, direct + single + double indirect block pointers, block/inode bitmap allocation and freeing, directory entry splitting/coalescing, inode caching for consistent hardlinks & deferred unlink, and clean metadata writeback verified by `e2fsck -fn`.

## Bare-Metal Framebuffer Acceleration

- `framebuffer_enable_backbuffer()` allocates a cached RAM shadow buffer once `heap_init()` is online. All glyph draws and `memmove()` scroll operations execute in system RAM and flush forward to VRAM with 64-bit stores—completely eliminating uncached MMIO VRAM reads on real laptop GPUs.
