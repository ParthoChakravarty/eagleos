#ifndef EAGLEOS_DEVFS_H
#define EAGLEOS_DEVFS_H

#include <eagleos/vfs.h>
#include <stdbool.h>

struct vfs_node *devfs_create_root(void);
bool devfs_is_fb_node(const struct vfs_node *node);
bool devfs_is_mouse_node(const struct vfs_node *node);
bool devfs_is_audio_node(const struct vfs_node *node);

#endif
