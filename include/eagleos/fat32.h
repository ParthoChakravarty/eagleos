#ifndef EAGLEOS_FAT32_H
#define EAGLEOS_FAT32_H

#include <eagleos/blkdev.h>
#include <eagleos/vfs.h>
#include <stdbool.h>
#include <stddef.h>

/* Probe and mount a FAT32 filesystem from a 512-byte sector block device.
 * Returns the root VFS directory node (with refcount 1), or NULL if not FAT32. */
struct vfs_node *fat32_mount(struct blkdev *dev);

/* Check whether a block device holds a valid FAT32 volume label (optional out). */
bool fat32_probe_label(struct blkdev *dev, char *label_out, size_t cap);

#endif
