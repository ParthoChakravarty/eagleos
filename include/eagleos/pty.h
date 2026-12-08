#ifndef EAGLEOS_PTY_H
#define EAGLEOS_PTY_H

#include <eagleos/syscall.h>
#include <eagleos/vfs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PTY_MAX_PAIRS 8U

void pty_init(void);

int  pty_open_ptmx(struct vfs_node *ptmx_node, uint32_t flags, struct vfs_node **out_master);
int  pty_pts_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out);
int  pty_pts_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out);

bool pty_is_node(const struct vfs_node *node);
bool pty_is_slave_node(const struct vfs_node *node);

int64_t pty_handle_ioctl(struct vfs_node *node, uint32_t req, uint64_t user_arg,
                         int (*copy_in)(void *dst, uint64_t src, size_t len),
                         int (*copy_out)(uint64_t dst, const void *src, size_t len));

size_t pty_active_count(void);

#endif
