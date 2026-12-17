#include <eagleos/unix_sock.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UNIX_RING_CAP      16384U
#define UNIX_MAX_BACKLOG   16U
#define UNIX_MAX_BOUND     32U

struct unix_ring {
    spinlock_t lock;
    uint8_t data[UNIX_RING_CAP];
    size_t head;
    size_t tail;
    size_t count;
    bool writer_closed;
    bool reader_closed;
    uint32_t refs;
};

enum unix_sock_state {
    USOCK_UNBOUND = 0,
    USOCK_BOUND,
    USOCK_LISTENING,
    USOCK_CONNECTED
};

struct unix_socket {
    spinlock_t lock;
    enum unix_sock_state state;
    char bound_path[VFS_PATH_MAX];
    bool nonblock;

    struct vfs_node *accept_q[UNIX_MAX_BACKLOG];
    size_t q_head;
    size_t q_tail;
    size_t q_count;
    size_t backlog_limit;

    struct unix_ring *rx_ring;
    struct unix_ring *tx_ring;
    bool shut_rd;
    bool shut_wr;
};

struct unix_bound_slot {
    bool active;
    char path[VFS_PATH_MAX];
    struct vfs_node *node;
};

static spinlock_t unix_reg_lock = SPINLOCK_INIT;
static struct unix_bound_slot bound_table[UNIX_MAX_BOUND];

static struct unix_ring *ring_alloc(void)
{
    struct unix_ring *r = (struct unix_ring *)kcalloc(1U, sizeof(struct unix_ring));
    if (r == NULL) { return NULL; }
    spinlock_init(&r->lock);
    r->refs = 2U;
    return r;
}

static void ring_drop(struct unix_ring *r, bool is_writer)
{
    if (r == NULL) { return; }
    uint64_t irq = spinlock_irq_save(&r->lock);
    if (is_writer) { r->writer_closed = true; }
    else { r->reader_closed = true; }
    uint32_t left = (r->refs > 0U) ? --r->refs : 0U;
    spinlock_irq_restore(&r->lock, irq);
    if (left == 0U) {
        kfree(r);
    }
}

static void unix_unregister_node(struct vfs_node *node)
{
    uint64_t irq = spinlock_irq_save(&unix_reg_lock);
    for (size_t i = 0; i < UNIX_MAX_BOUND; i++) {
        if (bound_table[i].active && bound_table[i].node == node) {
            bound_table[i].active = false;
            bound_table[i].node = NULL;
            bound_table[i].path[0] = '\0';
        }
    }
    spinlock_irq_restore(&unix_reg_lock, irq);
}

static int64_t unix_sock_read(struct vfs_node *node, uint64_t offset, void *out, size_t count)
{
    (void)offset;
    if (count == 0) { return 0; }
    struct unix_socket *s = (struct unix_socket *)node->fs_data;
    if (s == NULL) { return -EBADF; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (s->state != USOCK_CONNECTED || s->rx_ring == NULL) {
        spinlock_irq_restore(&s->lock, sirq);
        return -ENOTCONN;
    }
    if (s->shut_rd) {
        spinlock_irq_restore(&s->lock, sirq);
        return 0;
    }
    struct unix_ring *r = s->rx_ring;
    bool nb = s->nonblock;
    spinlock_irq_restore(&s->lock, sirq);

    uint8_t *dst = (uint8_t *)out;
    for (;;) {
        uint64_t irq = spinlock_irq_save(&r->lock);
        if (r->count > 0U) {
            size_t n = (r->count < count) ? r->count : count;
            for (size_t i = 0; i < n; i++) {
                dst[i] = r->data[r->tail];
                r->tail = (r->tail + 1U) % UNIX_RING_CAP;
            }
            r->count -= n;
            spinlock_irq_restore(&r->lock, irq);
            return (int64_t)n;
        }
        bool eof = r->writer_closed;
        spinlock_irq_restore(&r->lock, irq);

        if (eof) { return 0; }
        if (nb) { return -EAGAIN; }
        if (sched_has_pending_fatal_signal()) { return -EINTR; }
        sched_yield();
    }
}

static int64_t unix_sock_write(struct vfs_node *node, uint64_t offset, const void *in, size_t count)
{
    (void)offset;
    if (count == 0) { return 0; }
    struct unix_socket *s = (struct unix_socket *)node->fs_data;
    if (s == NULL) { return -EBADF; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (s->state != USOCK_CONNECTED || s->tx_ring == NULL) {
        spinlock_irq_restore(&s->lock, sirq);
        return -ENOTCONN;
    }
    if (s->shut_wr) {
        spinlock_irq_restore(&s->lock, sirq);
        (void)sched_send_signal((int)sched_current_pid(), SIGPIPE);
        return -EPIPE;
    }
    struct unix_ring *r = s->tx_ring;
    bool nb = s->nonblock;
    spinlock_irq_restore(&s->lock, sirq);

    const uint8_t *src = (const uint8_t *)in;
    size_t written = 0;
    while (written < count) {
        uint64_t irq = spinlock_irq_save(&r->lock);
        if (r->reader_closed) {
            spinlock_irq_restore(&r->lock, irq);
            (void)sched_send_signal((int)sched_current_pid(), SIGPIPE);
            return (written > 0U) ? (int64_t)written : -EPIPE;
        }
        size_t space = UNIX_RING_CAP - r->count;
        if (space > 0U) {
            size_t chunk = count - written;
            if (chunk > space) { chunk = space; }
            for (size_t i = 0; i < chunk; i++) {
                r->data[r->head] = src[written + i];
                r->head = (r->head + 1U) % UNIX_RING_CAP;
            }
            r->count += chunk;
            written += chunk;
            spinlock_irq_restore(&r->lock, irq);
            sched_wake_console();
            if (nb) { break; }
            continue;
        }
        spinlock_irq_restore(&r->lock, irq);

        if (nb) { return (written > 0U) ? (int64_t)written : -EAGAIN; }
        if (sched_has_pending_fatal_signal()) {
            return (written > 0U) ? (int64_t)written : -EINTR;
        }
        sched_yield();
    }

    return (int64_t)written;
}

static int unix_sock_poll(struct vfs_node *node, uint32_t events)
{
    struct unix_socket *s = (struct unix_socket *)node->fs_data;
    if (s == NULL) { return EAGLEOS_POLLERR; }
    int rev = 0;

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (s->state == USOCK_LISTENING) {
        if ((events & EAGLEOS_POLLIN) != 0U && s->q_count > 0U) {
            rev |= EAGLEOS_POLLIN;
        }
        spinlock_irq_restore(&s->lock, sirq);
        return rev;
    }

    if (s->state == USOCK_CONNECTED) {
        struct unix_ring *rx = s->rx_ring;
        struct unix_ring *tx = s->tx_ring;
        bool srd = s->shut_rd;
        bool swr = s->shut_wr;
        spinlock_irq_restore(&s->lock, sirq);

        if (rx != NULL) {
            uint64_t rirq = spinlock_irq_save(&rx->lock);
            if ((events & EAGLEOS_POLLIN) != 0U && (rx->count > 0U || rx->writer_closed || srd)) {
                rev |= EAGLEOS_POLLIN;
            }
            if (rx->writer_closed) {
                rev |= EAGLEOS_POLLHUP;
            }
            spinlock_irq_restore(&rx->lock, rirq);
        }
        if (tx != NULL) {
            uint64_t tirq = spinlock_irq_save(&tx->lock);
            if (tx->reader_closed) {
                rev |= EAGLEOS_POLLERR | EAGLEOS_POLLHUP;
            } else if (!swr && (events & EAGLEOS_POLLOUT) != 0U && tx->count < UNIX_RING_CAP) {
                rev |= EAGLEOS_POLLOUT;
            }
            spinlock_irq_restore(&tx->lock, tirq);
        }
        return rev;
    }

    spinlock_irq_restore(&s->lock, sirq);
    return EAGLEOS_POLLHUP;
}

static void unix_sock_release(struct vfs_node *node)
{
    unix_unregister_node(node);
    struct unix_socket *s = (struct unix_socket *)node->fs_data;
    if (s != NULL) {
        for (size_t i = 0; i < s->q_count; i++) {
            size_t idx = (s->q_head + i) % UNIX_MAX_BACKLOG;
            if (s->accept_q[idx] != NULL) {
                vfs_node_unref(s->accept_q[idx]);
                s->accept_q[idx] = NULL;
            }
        }
        ring_drop(s->rx_ring, false);
        ring_drop(s->tx_ring, true);
        sched_wake_console();
        kfree(s);
    }
    kfree(node);
}

static const struct vfs_ops unix_sock_ops = {
    .read = unix_sock_read,
    .write = unix_sock_write,
    .poll = unix_sock_poll,
    .release = unix_sock_release
};

static struct vfs_node *alloc_unix_vnode(bool nonblock)
{
    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    if (node == NULL) { return NULL; }
    struct unix_socket *s = (struct unix_socket *)kcalloc(1U, sizeof(struct unix_socket));
    if (s == NULL) { kfree(node); return NULL; }

    spinlock_init(&s->lock);
    s->state = USOCK_UNBOUND;
    s->nonblock = nonblock;

    node->ino = 0xFFFFFFFCULL;
    node->type = VFS_TYPE_SOCKET;
    node->mode = 0777U;
    node->nlink = 1U;
    node->refcount = 1U;
    node->ops = &unix_sock_ops;
    node->fs_data = s;
    return node;
}

bool unix_socket_is_vnode(const struct vfs_node *node)
{
    return node != NULL && node->type == VFS_TYPE_SOCKET && node->ops == &unix_sock_ops;
}

static int get_socket_from_fd(struct vfs_fd_table *table, int fd, struct vfs_file **file_out, struct unix_socket **sock_out)
{
    struct vfs_file *f = vfs_fd_get_file(table, fd);
    if (f == NULL) { return -EBADF; }
    if (!unix_socket_is_vnode(f->node) || f->node->fs_data == NULL) {
        vfs_file_put(f);
        return -ENOTSOCK;
    }
    *file_out = f;
    *sock_out = (struct unix_socket *)f->node->fs_data;
    return 0;
}

int unix_socket_create(struct vfs_fd_table *table, int domain, int type, int protocol)
{
    if (domain != EAGLEOS_AF_UNIX) { return -EAFNOSUPPORT; }
    int base_type = type & 0xFF;
    if (base_type != EAGLEOS_SOCK_STREAM) { return -EPROTONOSUPPORT; }
    if (protocol != 0) { return -EPROTONOSUPPORT; }

    bool nonblock = ((uint32_t)type & EAGLEOS_SOCK_NONBLOCK) != 0U;
    uint32_t fd_flags = VFS_O_RDWR |
                        (nonblock ? VFS_O_NONBLOCK : 0U) |
                        ((((uint32_t)type & EAGLEOS_SOCK_CLOEXEC) != 0U) ? VFS_O_CLOEXEC : 0U);

    struct vfs_node *node = alloc_unix_vnode(nonblock);
    if (node == NULL) { return -ENOMEM; }

    int fd = vfs_install_vnode_fd(table, node, fd_flags);
    vfs_node_unref(node);
    return fd;
}

int unix_socketpair(struct vfs_fd_table *table, int domain, int type, int protocol, int out_fds[2])
{
    if (out_fds == NULL) { return -EINVAL; }
    if (domain != EAGLEOS_AF_UNIX) { return -EAFNOSUPPORT; }
    int base_type = type & 0xFF;
    if (base_type != EAGLEOS_SOCK_STREAM) { return -EPROTONOSUPPORT; }
    if (protocol != 0) { return -EPROTONOSUPPORT; }

    bool nonblock = ((uint32_t)type & EAGLEOS_SOCK_NONBLOCK) != 0U;
    uint32_t fd_flags = VFS_O_RDWR |
                        (nonblock ? VFS_O_NONBLOCK : 0U) |
                        ((((uint32_t)type & EAGLEOS_SOCK_CLOEXEC) != 0U) ? VFS_O_CLOEXEC : 0U);

    struct vfs_node *n0 = alloc_unix_vnode(nonblock);
    struct vfs_node *n1 = alloc_unix_vnode(nonblock);
    struct unix_ring *r01 = ring_alloc();
    struct unix_ring *r10 = ring_alloc();
    if (n0 == NULL || n1 == NULL || r01 == NULL || r10 == NULL) {
        if (n0 != NULL) { vfs_node_unref(n0); }
        if (n1 != NULL) { vfs_node_unref(n1); }
        if (r01 != NULL) { kfree(r01); }
        if (r10 != NULL) { kfree(r10); }
        return -ENOMEM;
    }

    struct unix_socket *s0 = (struct unix_socket *)n0->fs_data;
    struct unix_socket *s1 = (struct unix_socket *)n1->fs_data;
    s0->state = USOCK_CONNECTED;
    s0->tx_ring = r01;
    s0->rx_ring = r10;
    s1->state = USOCK_CONNECTED;
    s1->rx_ring = r01;
    s1->tx_ring = r10;

    int fd0 = vfs_install_vnode_fd(table, n0, fd_flags);
    if (fd0 < 0) {
        vfs_node_unref(n0);
        vfs_node_unref(n1);
        return fd0;
    }
    int fd1 = vfs_install_vnode_fd(table, n1, fd_flags);
    if (fd1 < 0) {
        (void)vfs_close(table, fd0);
        vfs_node_unref(n0);
        vfs_node_unref(n1);
        return fd1;
    }

    vfs_node_unref(n0);
    vfs_node_unref(n1);
    out_fds[0] = fd0;
    out_fds[1] = fd1;
    return 0;
}

int unix_socket_bind(struct vfs_fd_table *table, const char *cwd, int fd, const char *sun_path)
{
    if (sun_path == NULL || sun_path[0] == '\0') { return -EINVAL; }

    struct vfs_file *f = NULL;
    struct unix_socket *s = NULL;
    int rc = get_socket_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    char normalized[VFS_PATH_MAX];
    rc = vfs_normalize_path(cwd, sun_path, normalized, sizeof(normalized));
    if (rc < 0) { vfs_file_put(f); return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (s->state != USOCK_UNBOUND) {
        spinlock_irq_restore(&s->lock, sirq);
        vfs_file_put(f);
        return -EINVAL;
    }
    spinlock_irq_restore(&s->lock, sirq);

    struct vfs_fd_table *kfds = vfs_kernel_fd_table();
    int marker_fd = vfs_open(kfds, "/", normalized, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_EXCL, 0755U);
    if (marker_fd < 0) {
        vfs_file_put(f);
        return (marker_fd == -EEXIST) ? -EADDRINUSE : marker_fd;
    }
    (void)vfs_close(kfds, marker_fd);

    uint64_t rirq = spinlock_irq_save(&unix_reg_lock);
    int slot = -1;
    for (size_t i = 0; i < UNIX_MAX_BOUND; i++) {
        if (bound_table[i].active && strcmp(bound_table[i].path, normalized) == 0) {
            spinlock_irq_restore(&unix_reg_lock, rirq);
            vfs_file_put(f);
            return -EADDRINUSE;
        }
        if (!bound_table[i].active && slot < 0) { slot = (int)i; }
    }
    if (slot < 0) {
        spinlock_irq_restore(&unix_reg_lock, rirq);
        (void)vfs_unlink("/", normalized);
        vfs_file_put(f);
        return -ENOBUFS;
    }

    bound_table[slot].active = true;
    strlcpy(bound_table[slot].path, normalized, sizeof(bound_table[slot].path));
    bound_table[slot].node = f->node;
    spinlock_irq_restore(&unix_reg_lock, rirq);

    sirq = spinlock_irq_save(&s->lock);
    strlcpy(s->bound_path, normalized, sizeof(s->bound_path));
    s->state = USOCK_BOUND;
    spinlock_irq_restore(&s->lock, sirq);

    vfs_file_put(f);
    return 0;
}

int unix_socket_listen(struct vfs_fd_table *table, int fd, int backlog)
{
    struct vfs_file *f = NULL;
    struct unix_socket *s = NULL;
    int rc = get_socket_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    size_t limit = (backlog <= 0) ? 4U : (size_t)backlog;
    if (limit > UNIX_MAX_BACKLOG) { limit = UNIX_MAX_BACKLOG; }

    uint64_t irq = spinlock_irq_save(&s->lock);
    if (s->state != USOCK_BOUND && s->state != USOCK_LISTENING) {
        spinlock_irq_restore(&s->lock, irq);
        vfs_file_put(f);
        return -EINVAL;
    }
    s->state = USOCK_LISTENING;
    s->backlog_limit = limit;
    spinlock_irq_restore(&s->lock, irq);

    vfs_file_put(f);
    return 0;
}

int unix_socket_connect(struct vfs_fd_table *table, const char *cwd, int fd, const char *sun_path)
{
    if (sun_path == NULL || sun_path[0] == '\0') { return -EINVAL; }

    struct vfs_file *f = NULL;
    struct unix_socket *client = NULL;
    int rc = get_socket_from_fd(table, fd, &f, &client);
    if (rc < 0) { return rc; }

    char normalized[VFS_PATH_MAX];
    rc = vfs_normalize_path(cwd, sun_path, normalized, sizeof(normalized));
    if (rc < 0) { vfs_file_put(f); return rc; }

    struct vfs_stat st;
    if (vfs_stat("/", normalized, &st) < 0) {
        vfs_file_put(f);
        return -ENOENT;
    }

    uint64_t rirq = spinlock_irq_save(&unix_reg_lock);
    struct vfs_node *listener_node = NULL;
    for (size_t i = 0; i < UNIX_MAX_BOUND; i++) {
        if (bound_table[i].active && strcmp(bound_table[i].path, normalized) == 0) {
            listener_node = bound_table[i].node;
            vfs_node_ref(listener_node);
            break;
        }
    }
    spinlock_irq_restore(&unix_reg_lock, rirq);

    if (listener_node == NULL) {
        vfs_file_put(f);
        return -ECONNREFUSED;
    }

    struct unix_socket *listener = (struct unix_socket *)listener_node->fs_data;
    struct vfs_node *server_peer_node = alloc_unix_vnode(false);
    struct unix_ring *c2s = ring_alloc();
    struct unix_ring *s2c = ring_alloc();
    if (server_peer_node == NULL || c2s == NULL || s2c == NULL) {
        if (server_peer_node != NULL) { vfs_node_unref(server_peer_node); }
        if (c2s != NULL) { kfree(c2s); }
        if (s2c != NULL) { kfree(s2c); }
        vfs_node_unref(listener_node);
        vfs_file_put(f);
        return -ENOMEM;
    }

    struct unix_socket *server_peer = (struct unix_socket *)server_peer_node->fs_data;
    server_peer->state = USOCK_CONNECTED;
    server_peer->rx_ring = c2s;
    server_peer->tx_ring = s2c;

    uint64_t cirq = spinlock_irq_save(&client->lock);
    if (client->state == USOCK_CONNECTED) {
        spinlock_irq_restore(&client->lock, cirq);
        vfs_node_unref(server_peer_node);
        ring_drop(c2s, true);
        ring_drop(s2c, false);
        vfs_node_unref(listener_node);
        vfs_file_put(f);
        return -EISCONN;
    }
    spinlock_irq_restore(&client->lock, cirq);

    uint64_t lirq = spinlock_irq_save(&listener->lock);
    if (listener->state != USOCK_LISTENING) {
        spinlock_irq_restore(&listener->lock, lirq);
        vfs_node_unref(server_peer_node);
        ring_drop(c2s, true);
        ring_drop(s2c, false);
        vfs_node_unref(listener_node);
        vfs_file_put(f);
        return -ECONNREFUSED;
    }
    if (listener->q_count >= listener->backlog_limit) {
        spinlock_irq_restore(&listener->lock, lirq);
        vfs_node_unref(server_peer_node);
        ring_drop(c2s, true);
        ring_drop(s2c, false);
        vfs_node_unref(listener_node);
        vfs_file_put(f);
        return -EAGAIN;
    }
    listener->accept_q[listener->q_tail] = server_peer_node;
    listener->q_tail = (listener->q_tail + 1U) % UNIX_MAX_BACKLOG;
    listener->q_count++;
    spinlock_irq_restore(&listener->lock, lirq);

    cirq = spinlock_irq_save(&client->lock);
    client->state = USOCK_CONNECTED;
    client->tx_ring = c2s;
    client->rx_ring = s2c;
    spinlock_irq_restore(&client->lock, cirq);
    sched_wake_console();

    vfs_node_unref(listener_node);
    vfs_file_put(f);
    return 0;
}

int unix_socket_accept(struct vfs_fd_table *table, int fd, char *peer_path_out, size_t peer_cap, uint32_t flags)
{
    struct vfs_file *f = NULL;
    struct unix_socket *listener = NULL;
    int rc = get_socket_from_fd(table, fd, &f, &listener);
    if (rc < 0) { return rc; }

    struct vfs_node *peer_node = NULL;
    for (;;) {
        uint64_t irq = spinlock_irq_save(&listener->lock);
        if (listener->state != USOCK_LISTENING) {
            spinlock_irq_restore(&listener->lock, irq);
            vfs_file_put(f);
            return -EINVAL;
        }
        if (listener->q_count > 0U) {
            peer_node = listener->accept_q[listener->q_head];
            listener->accept_q[listener->q_head] = NULL;
            listener->q_head = (listener->q_head + 1U) % UNIX_MAX_BACKLOG;
            listener->q_count--;
            spinlock_irq_restore(&listener->lock, irq);
            break;
        }
        bool nb = listener->nonblock || ((f->flags & VFS_O_NONBLOCK) != 0U);
        spinlock_irq_restore(&listener->lock, irq);

        if (nb) {
            vfs_file_put(f);
            return -EAGAIN;
        }
        if (sched_has_pending_fatal_signal()) {
            vfs_file_put(f);
            return -EINTR;
        }
        sched_yield();
    }

    bool child_nb = (flags & EAGLEOS_SOCK_NONBLOCK) != 0U;
    struct unix_socket *peer_sock = (struct unix_socket *)peer_node->fs_data;
    if (peer_sock != NULL) { peer_sock->nonblock = child_nb; }

    uint32_t fd_flags = VFS_O_RDWR |
                        (child_nb ? VFS_O_NONBLOCK : 0U) |
                        (((flags & EAGLEOS_SOCK_CLOEXEC) != 0U) ? VFS_O_CLOEXEC : 0U);

    int newfd = vfs_install_vnode_fd(table, peer_node, fd_flags);
    vfs_node_unref(peer_node);
    if (newfd >= 0 && peer_path_out != NULL && peer_cap > 0U) {
        peer_path_out[0] = '\0';
    }
    vfs_file_put(f);
    return newfd;
}

int unix_socket_shutdown(struct vfs_fd_table *table, int fd, int how)
{
    if (how != EAGLEOS_SHUT_RD && how != EAGLEOS_SHUT_WR && how != EAGLEOS_SHUT_RDWR) {
        return -EINVAL;
    }
    struct vfs_file *f = NULL;
    struct unix_socket *s = NULL;
    int rc = get_socket_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (s->state != USOCK_CONNECTED) {
        spinlock_irq_restore(&s->lock, sirq);
        vfs_file_put(f);
        return -ENOTCONN;
    }
    struct unix_ring *rx = s->rx_ring;
    struct unix_ring *tx = s->tx_ring;
    if (how == EAGLEOS_SHUT_RD || how == EAGLEOS_SHUT_RDWR) { s->shut_rd = true; }
    if (how == EAGLEOS_SHUT_WR || how == EAGLEOS_SHUT_RDWR) { s->shut_wr = true; }
    spinlock_irq_restore(&s->lock, sirq);

    if ((how == EAGLEOS_SHUT_RD || how == EAGLEOS_SHUT_RDWR) && rx != NULL) {
        uint64_t rirq = spinlock_irq_save(&rx->lock);
        rx->reader_closed = true;
        spinlock_irq_restore(&rx->lock, rirq);
    }
    if ((how == EAGLEOS_SHUT_WR || how == EAGLEOS_SHUT_RDWR) && tx != NULL) {
        uint64_t tirq = spinlock_irq_save(&tx->lock);
        tx->writer_closed = true;
        spinlock_irq_restore(&tx->lock, tirq);
    }

    vfs_file_put(f);
    return 0;
}

void unix_socket_set_nonblock(struct vfs_node *node, bool nonblock)
{
    if (!unix_socket_is_vnode(node)) { return; }
    struct unix_socket *s = (struct unix_socket *)node->fs_data;
    if (s == NULL) { return; }
    uint64_t irq = spinlock_irq_save(&s->lock);
    s->nonblock = nonblock;
    spinlock_irq_restore(&s->lock, irq);
}
