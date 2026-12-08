#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define UDP_MAX_SOCKETS     32U
#define UDP_RX_QUEUE_CAP    16U
#define UDP_MAX_PAYLOAD     (NET_ETH_MTU - 20U - 8U)
#define UDP_EPHEMERAL_MIN   49152U
#define UDP_EPHEMERAL_MAX   65535U

struct udp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} __attribute__((packed));

struct udp_dgram {
    uint32_t src_ip;    /* Host byte order */
    uint16_t src_port;  /* Host byte order */
    uint16_t len;
    uint8_t data[];
};

struct udp_socket {
    spinlock_t lock;
    bool active;
    bool nonblock;
    bool bound;
    bool connected;
    bool so_reuseaddr;
    bool so_broadcast;
    uint32_t rcv_timeout_ms;
    uint32_t bind_ip;   /* Host byte order (0 = INADDR_ANY) */
    uint16_t bind_port; /* Host byte order */
    uint32_t peer_ip;   /* Host byte order */
    uint16_t peer_port; /* Host byte order */
    struct udp_dgram *rx_q[UDP_RX_QUEUE_CAP];
    size_t rx_head;
    size_t rx_tail;
    size_t rx_count;
};

static struct udp_socket *udp_registry[UDP_MAX_SOCKETS];
static spinlock_t udp_reg_lock;
static uint16_t next_ephemeral_port = UDP_EPHEMERAL_MIN;

static uint16_t udp_checksum_be(uint32_t src_ip_host, uint32_t dst_ip_host,
                                const uint8_t *udp_pkt, size_t udp_len)
{
    uint32_t sum = 0U;
    sum += (src_ip_host >> 16) & 0xFFFFU;
    sum += src_ip_host & 0xFFFFU;
    sum += (dst_ip_host >> 16) & 0xFFFFU;
    sum += dst_ip_host & 0xFFFFU;
    sum += (uint32_t)IP_PROTO_UDP;
    sum += (uint32_t)udp_len;

    size_t rem = udp_len;
    const uint8_t *p = udp_pkt;
    while (rem >= 2U) {
        sum += (uint32_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
        p += 2;
        rem -= 2U;
    }
    if (rem == 1U) {
        sum += (uint32_t)((uint16_t)p[0] << 8);
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFU);
}

void udp_init(void)
{
    spinlock_init(&udp_reg_lock);
    memset(udp_registry, 0, sizeof(udp_registry));
    next_ephemeral_port = UDP_EPHEMERAL_MIN;
}

static bool port_in_use_locked(uint16_t port, uint32_t ip, const struct udp_socket *skip, bool reuse)
{
    for (size_t i = 0; i < UDP_MAX_SOCKETS; i++) {
        struct udp_socket *s = udp_registry[i];
        if (s == NULL || s == skip || !s->bound || s->bind_port != port) {
            continue;
        }
        if (reuse && s->so_reuseaddr) {
            continue;
        }
        if (ip == 0U || s->bind_ip == 0U || s->bind_ip == ip) {
            return true;
        }
    }
    return false;
}

static uint16_t alloc_ephemeral_port_locked(uint32_t bind_ip)
{
    uint16_t span = (uint16_t)(UDP_EPHEMERAL_MAX - UDP_EPHEMERAL_MIN + 1U);
    for (uint16_t attempt = 0; attempt < span; attempt++) {
        uint16_t cand = next_ephemeral_port;
        next_ephemeral_port = (cand >= UDP_EPHEMERAL_MAX) ? UDP_EPHEMERAL_MIN : (uint16_t)(cand + 1U);
        if (!port_in_use_locked(cand, bind_ip, NULL, false)) {
            return cand;
        }
    }
    return 0U;
}

static int ensure_bound(struct udp_socket *s)
{
    uint64_t rirq = spinlock_irq_save(&udp_reg_lock);
    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (!s->bound) {
        uint16_t port = alloc_ephemeral_port_locked(0U);
        if (port == 0U) {
            spinlock_irq_restore(&s->lock, sirq);
            spinlock_irq_restore(&udp_reg_lock, rirq);
            return -EADDRNOTAVAIL;
        }
        s->bind_ip = 0U;
        s->bind_port = port;
        s->bound = true;
    }
    spinlock_irq_restore(&s->lock, sirq);
    spinlock_irq_restore(&udp_reg_lock, rirq);
    return 0;
}

static int64_t udp_send_internal(struct udp_socket *s, const void *buf, size_t len,
                                 const struct eagleos_sockaddr_in *dst_addr)
{
    if (s == NULL || (len > 0U && buf == NULL)) { return -EINVAL; }
    if (len > UDP_MAX_PAYLOAD) { return -EMSGSIZE; }

    uint32_t dst_ip = 0U;
    uint16_t dst_port = 0U;
    bool allow_bcast = false;

    uint64_t sirq = spinlock_irq_save(&s->lock);
    allow_bcast = s->so_broadcast;
    if (dst_addr != NULL) {
        if (dst_addr->sin_family != EAGLEOS_AF_INET) {
            spinlock_irq_restore(&s->lock, sirq);
            return -EAFNOSUPPORT;
        }
        dst_ip = net_ntohl(dst_addr->sin_addr);
        dst_port = net_ntohs(dst_addr->sin_port);
    } else if (s->connected) {
        dst_ip = s->peer_ip;
        dst_port = s->peer_port;
    } else {
        spinlock_irq_restore(&s->lock, sirq);
        return -EDESTADDRREQ;
    }
    spinlock_irq_restore(&s->lock, sirq);

    if (dst_port == 0U) { return -EINVAL; }
    if (dst_ip == 0xFFFFFFFFU && !allow_bcast) { return -EACCES; }

    int brc = ensure_bound(s);
    if (brc < 0) { return brc; }

    sirq = spinlock_irq_save(&s->lock);
    uint16_t src_port = s->bind_port;
    spinlock_irq_restore(&s->lock, sirq);

    struct netdev *dev = netdev_default();
    bool is_loopback = ((dst_ip >> 24) == 127U) ||
                       (dev != NULL && dev->ip_addr != 0U && dst_ip == dev->ip_addr);
    bool is_bcast = (dst_ip == 0xFFFFFFFFU);
    if (!is_loopback) {
        if (dev == NULL) { return -ENODEV; }
        if (!dev->up) { return -ENETDOWN; }
        if (!is_bcast && dev->ip_addr == 0U) { return -ENETUNREACH; }
    }

    uint32_t src_ip = is_loopback ? dst_ip : dev->ip_addr;
    size_t udp_len = sizeof(struct udp_hdr) + len;
    uint8_t pkt[sizeof(struct udp_hdr) + UDP_MAX_PAYLOAD];
    struct udp_hdr *uh = (struct udp_hdr *)pkt;

    uh->src_port = net_htons(src_port);
    uh->dst_port = net_htons(dst_port);
    uh->length = net_htons((uint16_t)udp_len);
    uh->checksum = 0U;
    if (len > 0U) {
        memcpy(pkt + sizeof(*uh), buf, len);
    }

    uint16_t csum = udp_checksum_be(src_ip, dst_ip, pkt, udp_len);
    if (csum == 0U) { csum = 0xFFFFU; }
    uh->checksum = net_htons(csum);

    int rc = ipv4_send(dev, dst_ip, IP_PROTO_UDP, pkt, udp_len);
    if (rc < 0) { return rc; }
    return (int64_t)len;
}

static int64_t udp_recv_internal(struct udp_socket *s, void *buf, size_t len, uint32_t flags,
                                 struct eagleos_sockaddr_in *src_addr_out)
{
    if (s == NULL || (len > 0U && buf == NULL)) { return -EINVAL; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    bool nonblock = s->nonblock || ((flags & EAGLEOS_MSG_DONTWAIT) != 0U);
    bool peek = (flags & EAGLEOS_MSG_PEEK) != 0U;
    uint32_t timeout_ms = s->rcv_timeout_ms;
    spinlock_irq_restore(&s->lock, sirq);

    uint64_t deadline = 0ULL;
    if (!nonblock && timeout_ms > 0U) {
        uint64_t ticks = ((uint64_t)timeout_ms * TIMER_HZ + 999ULL) / 1000ULL;
        if (ticks == 0ULL) { ticks = 1ULL; }
        deadline = timer_get_ticks() + ticks;
    }

    uint32_t fast_polls = 0U;
    for (;;) {
        net_poll();

        sirq = spinlock_irq_save(&s->lock);
        if (s->rx_count > 0U) {
            struct udp_dgram *dg = s->rx_q[s->rx_tail];
            if (!peek) {
                s->rx_q[s->rx_tail] = NULL;
                s->rx_tail = (s->rx_tail + 1U) % UDP_RX_QUEUE_CAP;
                s->rx_count--;
            }
            size_t copy_n = (dg->len < len) ? dg->len : len;
            uint32_t sip = dg->src_ip;
            uint16_t sport = dg->src_port;
            if (copy_n > 0U) {
                memcpy(buf, dg->data, copy_n);
            }
            spinlock_irq_restore(&s->lock, sirq);

            if (!peek) { kfree(dg); }
            if (src_addr_out != NULL) {
                memset(src_addr_out, 0, sizeof(*src_addr_out));
                src_addr_out->sin_family = EAGLEOS_AF_INET;
                src_addr_out->sin_port = net_htons(sport);
                src_addr_out->sin_addr = net_htonl(sip);
            }
            return (int64_t)copy_n;
        }
        spinlock_irq_restore(&s->lock, sirq);

        if (nonblock) { return -EAGAIN; }
        if (deadline != 0ULL && timer_get_ticks() >= deadline) { return -EAGAIN; }
        if (sched_has_pending_fatal_signal()) { return -EINTR; }

        if (fast_polls < 16U) {
            fast_polls++;
            sched_yield();
        } else {
            sched_sleep_ms(10ULL);
        }
    }
}

static int64_t udp_vfs_read(struct vfs_node *node, uint64_t offset, void *out, size_t count)
{
    (void)offset;
    struct udp_socket *s = (struct udp_socket *)node->fs_data;
    return udp_recv_internal(s, out, count, 0U, NULL);
}

static int64_t udp_vfs_write(struct vfs_node *node, uint64_t offset, const void *in, size_t count)
{
    (void)offset;
    struct udp_socket *s = (struct udp_socket *)node->fs_data;
    return udp_send_internal(s, in, count, NULL);
}

static int udp_vfs_poll(struct vfs_node *node, uint32_t events)
{
    struct udp_socket *s = (struct udp_socket *)node->fs_data;
    if (s == NULL) { return EAGLEOS_POLLERR; }

    int rev = 0;
    uint64_t sirq = spinlock_irq_save(&s->lock);
    if ((events & EAGLEOS_POLLIN) != 0U && s->rx_count > 0U) {
        rev |= EAGLEOS_POLLIN;
    }
    if ((events & EAGLEOS_POLLOUT) != 0U) {
        rev |= EAGLEOS_POLLOUT;
    }
    spinlock_irq_restore(&s->lock, sirq);
    return rev;
}

static void udp_vfs_release(struct vfs_node *node)
{
    if (node == NULL) { return; }
    struct udp_socket *s = (struct udp_socket *)node->fs_data;
    if (s != NULL) {
        uint64_t rirq = spinlock_irq_save(&udp_reg_lock);
        for (size_t i = 0; i < UDP_MAX_SOCKETS; i++) {
            if (udp_registry[i] == s) {
                udp_registry[i] = NULL;
                break;
            }
        }
        spinlock_irq_restore(&udp_reg_lock, rirq);

        uint64_t sirq = spinlock_irq_save(&s->lock);
        while (s->rx_count > 0U) {
            struct udp_dgram *dg = s->rx_q[s->rx_tail];
            s->rx_q[s->rx_tail] = NULL;
            s->rx_tail = (s->rx_tail + 1U) % UDP_RX_QUEUE_CAP;
            s->rx_count--;
            if (dg != NULL) { kfree(dg); }
        }
        s->active = false;
        spinlock_irq_restore(&s->lock, sirq);
        kfree(s);
    }
    kfree(node);
}

static const struct vfs_ops udp_sock_ops = {
    .read = udp_vfs_read,
    .write = udp_vfs_write,
    .poll = udp_vfs_poll,
    .release = udp_vfs_release
};

bool udp_socket_is_vnode(const struct vfs_node *node)
{
    return node != NULL && node->type == VFS_TYPE_SOCKET && node->ops == &udp_sock_ops;
}

static int get_udp_from_fd(struct vfs_fd_table *table, int fd,
                           struct vfs_file **file_out, struct udp_socket **sock_out)
{
    struct vfs_file *f = vfs_fd_get_file(table, fd);
    if (f == NULL) { return -EBADF; }
    if (!udp_socket_is_vnode(f->node) || f->node->fs_data == NULL) {
        vfs_file_put(f);
        return -ENOTSOCK;
    }
    *file_out = f;
    *sock_out = (struct udp_socket *)f->node->fs_data;
    return 0;
}

void udp_input(struct netdev *dev, uint32_t src_ip, uint32_t dst_ip,
               const uint8_t *payload, size_t len)
{
    (void)dev;
    if (payload == NULL || len < sizeof(struct udp_hdr)) {
        return;
    }

    struct udp_hdr uh;
    memcpy(&uh, payload, sizeof(uh));
    uint16_t src_port = net_ntohs(uh.src_port);
    uint16_t dst_port = net_ntohs(uh.dst_port);
    uint16_t udp_len = net_ntohs(uh.length);
    if (udp_len < sizeof(struct udp_hdr) || (size_t)udp_len > len || dst_port == 0U) {
        return;
    }

    if (uh.checksum != 0U) {
        if (udp_checksum_be(src_ip, dst_ip, payload, (size_t)udp_len) != 0U) {
            if (dev != NULL) { dev->rx_errors++; }
            return;
        }
    }

    size_t data_len = (size_t)udp_len - sizeof(struct udp_hdr);
    const uint8_t *data = payload + sizeof(struct udp_hdr);

    uint64_t rirq = spinlock_irq_save(&udp_reg_lock);
    for (size_t i = 0; i < UDP_MAX_SOCKETS; i++) {
        struct udp_socket *s = udp_registry[i];
        if (s == NULL || !s->active || !s->bound || s->bind_port != dst_port) {
            continue;
        }
        if (s->bind_ip != 0U && dst_ip != 0xFFFFFFFFU && s->bind_ip != dst_ip) {
            continue;
        }
        if (s->connected && (s->peer_ip != src_ip || s->peer_port != src_port)) {
            continue;
        }

        uint64_t sirq = spinlock_irq_save(&s->lock);
        if (s->rx_count < UDP_RX_QUEUE_CAP) {
            struct udp_dgram *dg = (struct udp_dgram *)kmalloc(sizeof(struct udp_dgram) + data_len);
            if (dg != NULL) {
                dg->src_ip = src_ip;
                dg->src_port = src_port;
                dg->len = (uint16_t)data_len;
                if (data_len > 0U) {
                    memcpy(dg->data, data, data_len);
                }
                s->rx_q[s->rx_head] = dg;
                s->rx_head = (s->rx_head + 1U) % UDP_RX_QUEUE_CAP;
                s->rx_count++;
            }
        }
        spinlock_irq_restore(&s->lock, sirq);
        if (dst_ip != 0xFFFFFFFFU) {
            break;
        }
    }
    spinlock_irq_restore(&udp_reg_lock, rirq);
}

int udp_socket_create(struct vfs_fd_table *table, int type, int protocol)
{
    if (protocol != 0 && protocol != EAGLEOS_IPPROTO_UDP) {
        return -EPROTONOSUPPORT;
    }

    bool nonblock = ((uint32_t)type & EAGLEOS_SOCK_NONBLOCK) != 0U;
    uint32_t fd_flags = VFS_O_RDWR |
                        (nonblock ? VFS_O_NONBLOCK : 0U) |
                        ((((uint32_t)type & EAGLEOS_SOCK_CLOEXEC) != 0U) ? VFS_O_CLOEXEC : 0U);

    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    if (node == NULL) { return -ENOMEM; }
    struct udp_socket *s = (struct udp_socket *)kcalloc(1U, sizeof(struct udp_socket));
    if (s == NULL) { kfree(node); return -ENOMEM; }

    spinlock_init(&s->lock);
    s->active = true;
    s->nonblock = nonblock;

    uint64_t rirq = spinlock_irq_save(&udp_reg_lock);
    bool registered = false;
    for (size_t i = 0; i < UDP_MAX_SOCKETS; i++) {
        if (udp_registry[i] == NULL) {
            udp_registry[i] = s;
            registered = true;
            break;
        }
    }
    spinlock_irq_restore(&udp_reg_lock, rirq);

    if (!registered) {
        kfree(s);
        kfree(node);
        return -ENFILE;
    }

    node->ino = 0xFFFFFFFBULL;
    node->type = VFS_TYPE_SOCKET;
    node->mode = 0777U;
    node->nlink = 1U;
    node->refcount = 1U;
    node->ops = &udp_sock_ops;
    node->fs_data = s;

    int fd = vfs_install_vnode_fd(table, node, fd_flags);
    vfs_node_unref(node);
    return fd;
}

int udp_socket_bind(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr)
{
    if (addr == NULL) { return -EINVAL; }
    if (addr->sin_family != EAGLEOS_AF_INET) { return -EAFNOSUPPORT; }

    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint32_t want_ip = net_ntohl(addr->sin_addr);
    uint16_t want_port = net_ntohs(addr->sin_port);

    uint64_t rirq = spinlock_irq_save(&udp_reg_lock);
    uint64_t sirq = spinlock_irq_save(&s->lock);

    if (want_port == 0U) {
        want_port = alloc_ephemeral_port_locked(want_ip);
        if (want_port == 0U) {
            spinlock_irq_restore(&s->lock, sirq);
            spinlock_irq_restore(&udp_reg_lock, rirq);
            vfs_file_put(f);
            return -EADDRNOTAVAIL;
        }
    } else if (port_in_use_locked(want_port, want_ip, s, s->so_reuseaddr)) {
        spinlock_irq_restore(&s->lock, sirq);
        spinlock_irq_restore(&udp_reg_lock, rirq);
        vfs_file_put(f);
        return -EADDRINUSE;
    }

    s->bind_ip = want_ip;
    s->bind_port = want_port;
    s->bound = true;

    spinlock_irq_restore(&s->lock, sirq);
    spinlock_irq_restore(&udp_reg_lock, rirq);
    vfs_file_put(f);
    return 0;
}

int udp_socket_connect(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr)
{
    if (addr == NULL) { return -EINVAL; }
    if (addr->sin_family != EAGLEOS_AF_INET) { return -EAFNOSUPPORT; }

    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    rc = ensure_bound(s);
    if (rc < 0) {
        vfs_file_put(f);
        return rc;
    }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    s->peer_ip = net_ntohl(addr->sin_addr);
    s->peer_port = net_ntohs(addr->sin_port);
    s->connected = (s->peer_port != 0U);
    spinlock_irq_restore(&s->lock, sirq);

    vfs_file_put(f);
    return 0;
}

int64_t udp_socket_sendto(struct vfs_fd_table *table, int fd, const void *buf, size_t len,
                          uint32_t flags, const struct eagleos_sockaddr_in *dst_addr)
{
    (void)flags;
    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    int64_t sent = udp_send_internal(s, buf, len, dst_addr);
    vfs_file_put(f);
    return sent;
}

int64_t udp_socket_recvfrom(struct vfs_fd_table *table, int fd, void *buf, size_t len,
                            uint32_t flags, struct eagleos_sockaddr_in *src_addr_out)
{
    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    int64_t n = udp_recv_internal(s, buf, len, flags, src_addr_out);
    vfs_file_put(f);
    return n;
}

int udp_socket_getsockname(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out)
{
    if (out == NULL) { return -EINVAL; }
    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    memset(out, 0, sizeof(*out));
    out->sin_family = EAGLEOS_AF_INET;

    uint64_t sirq = spinlock_irq_save(&s->lock);
    out->sin_addr = net_htonl(s->bind_ip);
    out->sin_port = net_htons(s->bind_port);
    spinlock_irq_restore(&s->lock, sirq);

    vfs_file_put(f);
    return 0;
}

int udp_socket_getpeername(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out)
{
    if (out == NULL) { return -EINVAL; }
    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (!s->connected) {
        spinlock_irq_restore(&s->lock, sirq);
        vfs_file_put(f);
        return -ENOTCONN;
    }
    memset(out, 0, sizeof(*out));
    out->sin_family = EAGLEOS_AF_INET;
    out->sin_addr = net_htonl(s->peer_ip);
    out->sin_port = net_htons(s->peer_port);
    spinlock_irq_restore(&s->lock, sirq);

    vfs_file_put(f);
    return 0;
}

int udp_socket_setsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          const void *optval, size_t optlen)
{
    if (level != EAGLEOS_SOL_SOCKET) { return -ENOPROTOOPT; }
    if (optval == NULL) { return -EFAULT; }

    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    switch (optname) {
        case EAGLEOS_SO_REUSEADDR:
            if (optlen < sizeof(int)) { rc = -EINVAL; break; }
            s->so_reuseaddr = (*(const int *)optval != 0);
            rc = 0;
            break;
        case EAGLEOS_SO_BROADCAST:
            if (optlen < sizeof(int)) { rc = -EINVAL; break; }
            s->so_broadcast = (*(const int *)optval != 0);
            rc = 0;
            break;
        case EAGLEOS_SO_RCVTIMEO:
            if (optlen < sizeof(struct eagleos_timeval)) { rc = -EINVAL; break; }
            {
                struct eagleos_timeval tv;
                memcpy(&tv, optval, sizeof(tv));
                if (tv.tv_sec < 0 || tv.tv_usec < 0) { rc = -EINVAL; break; }
                uint64_t ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL;
                if (ms == 0ULL && tv.tv_usec > 0) { ms = 1ULL; }
                if (ms > 60000ULL) { ms = 60000ULL; }
                s->rcv_timeout_ms = (uint32_t)ms;
                rc = 0;
            }
            break;
        case EAGLEOS_SO_SNDTIMEO:
            if (optlen < sizeof(struct eagleos_timeval)) { rc = -EINVAL; break; }
            rc = 0;
            break;
        default:
            rc = -ENOPROTOOPT;
            break;
    }
    spinlock_irq_restore(&s->lock, sirq);
    vfs_file_put(f);
    return rc;
}

int udp_socket_getsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          void *optval, size_t *optlen_inout)
{
    if (level != EAGLEOS_SOL_SOCKET) { return -ENOPROTOOPT; }
    if (optval == NULL || optlen_inout == NULL) { return -EFAULT; }

    struct vfs_file *f = NULL;
    struct udp_socket *s = NULL;
    int rc = get_udp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    switch (optname) {
        case EAGLEOS_SO_REUSEADDR:
            if (*optlen_inout < sizeof(int)) { rc = -EINVAL; break; }
            *(int *)optval = s->so_reuseaddr ? 1 : 0;
            *optlen_inout = sizeof(int);
            rc = 0;
            break;
        case EAGLEOS_SO_BROADCAST:
            if (*optlen_inout < sizeof(int)) { rc = -EINVAL; break; }
            *(int *)optval = s->so_broadcast ? 1 : 0;
            *optlen_inout = sizeof(int);
            rc = 0;
            break;
        case EAGLEOS_SO_ERROR:
            if (*optlen_inout < sizeof(int)) { rc = -EINVAL; break; }
            *(int *)optval = 0;
            *optlen_inout = sizeof(int);
            rc = 0;
            break;
        case EAGLEOS_SO_RCVTIMEO:
            if (*optlen_inout < sizeof(struct eagleos_timeval)) { rc = -EINVAL; break; }
            {
                struct eagleos_timeval tv;
                tv.tv_sec = (int64_t)(s->rcv_timeout_ms / 1000U);
                tv.tv_usec = (int64_t)((s->rcv_timeout_ms % 1000U) * 1000U);
                memcpy(optval, &tv, sizeof(tv));
                *optlen_inout = sizeof(tv);
                rc = 0;
            }
            break;
        default:
            rc = -ENOPROTOOPT;
            break;
    }
    spinlock_irq_restore(&s->lock, sirq);
    vfs_file_put(f);
    return rc;
}
