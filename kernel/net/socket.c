#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/string.h>
#include <eagleos/unix_sock.h>

#include <stddef.h>
#include <stdint.h>

enum sock_kind {
    SOCK_KIND_NONE = 0,
    SOCK_KIND_UNIX = 1,
    SOCK_KIND_UDP  = 2,
    SOCK_KIND_TCP  = 3
};

static int classify_fd(struct vfs_fd_table *table, int fd, enum sock_kind *kind_out)
{
    struct vfs_file *f = vfs_fd_get_file(table, fd);
    if (f == NULL) { return -EBADF; }
    if (f->node == NULL || f->node->type != VFS_TYPE_SOCKET) {
        vfs_file_put(f);
        return -ENOTSOCK;
    }
    if (unix_socket_is_vnode(f->node)) {
        *kind_out = SOCK_KIND_UNIX;
    } else if (udp_socket_is_vnode(f->node)) {
        *kind_out = SOCK_KIND_UDP;
    } else if (tcp_socket_is_vnode(f->node)) {
        *kind_out = SOCK_KIND_TCP;
    } else {
        vfs_file_put(f);
        return -ENOTSOCK;
    }
    vfs_file_put(f);
    return 0;
}

static int parse_unix_path(const void *addr, size_t addrlen, char *out, size_t out_cap)
{
    if (addr == NULL || addrlen < sizeof(uint16_t) + 1U) { return -EINVAL; }
    struct eagleos_sockaddr_un su;
    memset(&su, 0, sizeof(su));
    size_t copy_len = (addrlen < sizeof(su)) ? addrlen : sizeof(su);
    memcpy(&su, addr, copy_len);
    if (su.sun_family != EAGLEOS_AF_UNIX) { return -EAFNOSUPPORT; }
    size_t max_path = copy_len - sizeof(uint16_t);
    if (max_path >= sizeof(su.sun_path)) { max_path = sizeof(su.sun_path) - 1U; }
    su.sun_path[max_path] = '\0';
    if (su.sun_path[0] == '\0') { return -EINVAL; }
    strlcpy(out, su.sun_path, out_cap);
    return 0;
}

int net_sock_create(struct vfs_fd_table *table, int domain, int type, int protocol)
{
    if (domain == EAGLEOS_AF_UNIX) {
        return unix_socket_create(table, domain, type, protocol);
    }
    if (domain == EAGLEOS_AF_INET) {
        int base_type = type & 0xFF;
        if (base_type == EAGLEOS_SOCK_DGRAM) {
            return udp_socket_create(table, type, protocol);
        }
        if (base_type == EAGLEOS_SOCK_STREAM) {
            return tcp_socket_create(table, type, protocol);
        }
        return -EPROTONOSUPPORT;
    }
    return -EAFNOSUPPORT;
}

int net_sock_bind(struct vfs_fd_table *table, const char *cwd, int fd,
                  const void *addr, size_t addrlen)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UNIX) {
        char path[VFS_PATH_MAX];
        rc = parse_unix_path(addr, addrlen, path, sizeof(path));
        if (rc < 0) { return rc; }
        return unix_socket_bind(table, cwd, fd, path);
    }
    if (kind == SOCK_KIND_UDP || kind == SOCK_KIND_TCP) {
        if (addr == NULL || addrlen < sizeof(struct eagleos_sockaddr_in)) { return -EINVAL; }
        struct eagleos_sockaddr_in sin;
        memcpy(&sin, addr, sizeof(sin));
        return (kind == SOCK_KIND_UDP) ? udp_socket_bind(table, fd, &sin)
                                       : tcp_socket_bind(table, fd, &sin);
    }
    return -ENOTSOCK;
}

int net_sock_listen(struct vfs_fd_table *table, int fd, int backlog)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }
    if (kind == SOCK_KIND_UNIX) {
        return unix_socket_listen(table, fd, backlog);
    }
    if (kind == SOCK_KIND_TCP) {
        return tcp_socket_listen(table, fd, backlog);
    }
    return -EOPNOTSUPP;
}

int net_sock_accept(struct vfs_fd_table *table, int fd, void *addr_out,
                    uint32_t *addrlen_inout, uint32_t flags)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UNIX) {
        char peer_path[108];
        peer_path[0] = '\0';
        int newfd = unix_socket_accept(table, fd, peer_path, sizeof(peer_path), flags);
        if (newfd < 0) { return newfd; }
        if (addr_out != NULL && addrlen_inout != NULL && *addrlen_inout >= sizeof(uint16_t)) {
            struct eagleos_sockaddr_un su;
            memset(&su, 0, sizeof(su));
            su.sun_family = EAGLEOS_AF_UNIX;
            uint32_t actual = (uint32_t)sizeof(uint16_t);
            uint32_t copy_n = (*addrlen_inout < actual) ? *addrlen_inout : actual;
            memcpy(addr_out, &su, copy_n);
            *addrlen_inout = actual;
        }
        return newfd;
    }
    if (kind == SOCK_KIND_TCP) {
        struct eagleos_sockaddr_in peer;
        memset(&peer, 0, sizeof(peer));
        int newfd = tcp_socket_accept(table, fd, &peer, flags);
        if (newfd < 0) { return newfd; }
        if (addr_out != NULL && addrlen_inout != NULL) {
            uint32_t actual = (uint32_t)sizeof(peer);
            uint32_t copy_n = (*addrlen_inout < actual) ? *addrlen_inout : actual;
            memcpy(addr_out, &peer, copy_n);
            *addrlen_inout = actual;
        }
        return newfd;
    }
    return -EOPNOTSUPP;
}

int net_sock_connect(struct vfs_fd_table *table, const char *cwd, int fd,
                     const void *addr, size_t addrlen)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UNIX) {
        char path[VFS_PATH_MAX];
        rc = parse_unix_path(addr, addrlen, path, sizeof(path));
        if (rc < 0) { return rc; }
        return unix_socket_connect(table, cwd, fd, path);
    }
    if (kind == SOCK_KIND_UDP || kind == SOCK_KIND_TCP) {
        if (addr == NULL || addrlen < sizeof(struct eagleos_sockaddr_in)) { return -EINVAL; }
        struct eagleos_sockaddr_in sin;
        memcpy(&sin, addr, sizeof(sin));
        return (kind == SOCK_KIND_UDP) ? udp_socket_connect(table, fd, &sin)
                                       : tcp_socket_connect(table, fd, &sin);
    }
    return -ENOTSOCK;
}

int net_sock_shutdown(struct vfs_fd_table *table, int fd, int how)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }
    if (kind == SOCK_KIND_UNIX) {
        return unix_socket_shutdown(table, fd, how);
    }
    if (kind == SOCK_KIND_UDP) {
        return 0;
    }
    if (kind == SOCK_KIND_TCP) {
        return tcp_socket_shutdown(table, fd, how);
    }
    return -ENOTSOCK;
}

int64_t net_sock_sendto(struct vfs_fd_table *table, int fd, const void *buf, size_t len,
                        uint32_t flags, const void *addr, size_t addrlen)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UNIX) {
        return vfs_write(table, fd, buf, len);
    }
    if (kind == SOCK_KIND_UDP) {
        struct eagleos_sockaddr_in sin;
        const struct eagleos_sockaddr_in *sin_ptr = NULL;
        if (addr != NULL && addrlen > 0U) {
            if (addrlen < sizeof(sin)) { return -EINVAL; }
            memcpy(&sin, addr, sizeof(sin));
            sin_ptr = &sin;
        }
        return udp_socket_sendto(table, fd, buf, len, flags, sin_ptr);
    }
    if (kind == SOCK_KIND_TCP) {
        return tcp_socket_sendto(table, fd, buf, len, flags);
    }
    return -ENOTSOCK;
}

int64_t net_sock_recvfrom(struct vfs_fd_table *table, int fd, void *buf, size_t len,
                          uint32_t flags, void *addr_out, uint32_t *addrlen_inout)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UNIX) {
        if (addrlen_inout != NULL) { *addrlen_inout = 0U; }
        return vfs_read(table, fd, buf, len);
    }
    if (kind == SOCK_KIND_UDP) {
        struct eagleos_sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        int64_t n = udp_socket_recvfrom(table, fd, buf, len, flags,
                                        (addr_out != NULL) ? &sin : NULL);
        if (n < 0) { return n; }
        if (addr_out != NULL && addrlen_inout != NULL) {
            uint32_t actual = (uint32_t)sizeof(sin);
            uint32_t copy_n = (*addrlen_inout < actual) ? *addrlen_inout : actual;
            memcpy(addr_out, &sin, copy_n);
            *addrlen_inout = actual;
        }
        return n;
    }
    if (kind == SOCK_KIND_TCP) {
        int64_t n = tcp_socket_recvfrom(table, fd, buf, len, flags);
        if (n < 0) { return n; }
        if (addr_out != NULL && addrlen_inout != NULL) {
            struct eagleos_sockaddr_in peer;
            if (tcp_socket_getpeername(table, fd, &peer) == 0) {
                uint32_t actual = (uint32_t)sizeof(peer);
                uint32_t copy_n = (*addrlen_inout < actual) ? *addrlen_inout : actual;
                memcpy(addr_out, &peer, copy_n);
                *addrlen_inout = actual;
            } else {
                *addrlen_inout = 0U;
            }
        }
        return n;
    }
    return -ENOTSOCK;
}

int net_sock_getsockname(struct vfs_fd_table *table, int fd, void *addr_out,
                         uint32_t *addrlen_inout)
{
    if (addr_out == NULL || addrlen_inout == NULL) { return -EFAULT; }
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UDP || kind == SOCK_KIND_TCP) {
        struct eagleos_sockaddr_in sin;
        rc = (kind == SOCK_KIND_UDP) ? udp_socket_getsockname(table, fd, &sin)
                                     : tcp_socket_getsockname(table, fd, &sin);
        if (rc < 0) { return rc; }
        uint32_t actual = (uint32_t)sizeof(sin);
        uint32_t copy_n = (*addrlen_inout < actual) ? *addrlen_inout : actual;
        memcpy(addr_out, &sin, copy_n);
        *addrlen_inout = actual;
        return 0;
    }
    if (kind == SOCK_KIND_UNIX) {
        struct eagleos_sockaddr_un su;
        memset(&su, 0, sizeof(su));
        su.sun_family = EAGLEOS_AF_UNIX;
        uint32_t actual = (uint32_t)sizeof(uint16_t);
        uint32_t copy_n = (*addrlen_inout < actual) ? *addrlen_inout : actual;
        memcpy(addr_out, &su, copy_n);
        *addrlen_inout = actual;
        return 0;
    }
    return -ENOTSOCK;
}

int net_sock_getpeername(struct vfs_fd_table *table, int fd, void *addr_out,
                         uint32_t *addrlen_inout)
{
    if (addr_out == NULL || addrlen_inout == NULL) { return -EFAULT; }
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UDP || kind == SOCK_KIND_TCP) {
        struct eagleos_sockaddr_in sin;
        rc = (kind == SOCK_KIND_UDP) ? udp_socket_getpeername(table, fd, &sin)
                                     : tcp_socket_getpeername(table, fd, &sin);
        if (rc < 0) { return rc; }
        uint32_t actual = (uint32_t)sizeof(sin);
        uint32_t copy_n = (*addrlen_inout < actual) ? *addrlen_inout : actual;
        memcpy(addr_out, &sin, copy_n);
        *addrlen_inout = actual;
        return 0;
    }
    return -EOPNOTSUPP;
}

int net_sock_setsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                        const void *optval, size_t optlen)
{
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UDP) {
        return udp_socket_setsockopt(table, fd, level, optname, optval, optlen);
    }
    if (kind == SOCK_KIND_TCP) {
        return tcp_socket_setsockopt(table, fd, level, optname, optval, optlen);
    }
    if (kind == SOCK_KIND_UNIX && level == EAGLEOS_SOL_SOCKET && optname == EAGLEOS_SO_REUSEADDR) {
        return 0;
    }
    return -ENOPROTOOPT;
}

int net_sock_getsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                        void *optval, uint32_t *optlen_inout)
{
    if (optval == NULL || optlen_inout == NULL) { return -EFAULT; }
    enum sock_kind kind = SOCK_KIND_NONE;
    int rc = classify_fd(table, fd, &kind);
    if (rc < 0) { return rc; }

    if (kind == SOCK_KIND_UDP || kind == SOCK_KIND_TCP) {
        size_t sz = (size_t)*optlen_inout;
        rc = (kind == SOCK_KIND_UDP) ? udp_socket_getsockopt(table, fd, level, optname, optval, &sz)
                                     : tcp_socket_getsockopt(table, fd, level, optname, optval, &sz);
        if (rc == 0) { *optlen_inout = (uint32_t)sz; }
        return rc;
    }
    if (kind == SOCK_KIND_UNIX && level == EAGLEOS_SOL_SOCKET && optname == EAGLEOS_SO_ERROR) {
        if (*optlen_inout < sizeof(int)) { return -EINVAL; }
        *(int *)optval = 0;
        *optlen_inout = (uint32_t)sizeof(int);
        return 0;
    }
    return -ENOPROTOOPT;
}
