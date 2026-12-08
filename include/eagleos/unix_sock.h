#ifndef EAGLEOS_UNIX_SOCK_H
#define EAGLEOS_UNIX_SOCK_H

#include <eagleos/vfs.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool unix_socket_is_vnode(const struct vfs_node *node);
int unix_socket_create(struct vfs_fd_table *table, int domain, int type, int protocol);
int unix_socketpair(struct vfs_fd_table *table, int domain, int type, int protocol, int out_fds[2]);
int unix_socket_bind(struct vfs_fd_table *table, const char *cwd, int fd, const char *sun_path);
int unix_socket_listen(struct vfs_fd_table *table, int fd, int backlog);
int unix_socket_accept(struct vfs_fd_table *table, int fd, char *peer_path_out, size_t peer_cap, uint32_t flags);
int unix_socket_connect(struct vfs_fd_table *table, const char *cwd, int fd, const char *sun_path);
int unix_socket_shutdown(struct vfs_fd_table *table, int fd, int how);
void unix_socket_set_nonblock(struct vfs_node *node, bool nonblock);

#endif
