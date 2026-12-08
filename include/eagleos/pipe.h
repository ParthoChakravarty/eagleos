#ifndef EAGLEOS_PIPE_H
#define EAGLEOS_PIPE_H

#include <eagleos/vfs.h>

int pipe_create(struct vfs_fd_table *table, int out_fds[2]);

#endif
