#ifndef EAGLEOS_EXT2_H
#define EAGLEOS_EXT2_H

#include <eagleos/blkdev.h>
#include <eagleos/vfs.h>

struct vfs_node *ext2_mount(struct blkdev *dev);

#endif
