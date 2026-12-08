#ifndef EAGLEOS_SHMFS_H
#define EAGLEOS_SHMFS_H

#include <eagleos/vfs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct vfs_node *shmfs_create_root(void);
bool shmfs_is_file_node(const struct vfs_node *node);
bool shmfs_get_page_phys(struct vfs_node *node, size_t page_index, uint64_t *phys_out);

#endif
