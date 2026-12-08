#include <eagleos/pipe.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PIPE_CAPACITY 4096U

struct pipe_buffer {
    spinlock_t lock;
    uint8_t data[PIPE_CAPACITY];
    size_t head;
    size_t tail;
    size_t count;
    uint32_t readers;
    uint32_t writers;
};

struct pipe_endpoint {
    struct pipe_buffer *buf;
    bool is_write;
};

static void pipe_buffer_maybe_free(struct pipe_buffer *buf)
{
    uint64_t irq = spinlock_irq_save(&buf->lock);
    bool dead = (buf->readers == 0U && buf->writers == 0U);
    spinlock_irq_restore(&buf->lock, irq);
    if (dead) {
        kfree(buf);
    }
}

static int64_t pipe_read(struct vfs_node *node, uint64_t offset, void *out, size_t count)
{
    (void)offset;
    if (count == 0) { return 0; }

    struct pipe_endpoint *ep = (struct pipe_endpoint *)node->fs_data;
    if (ep == NULL || ep->is_write) { return -EBADF; }

    struct pipe_buffer *p = ep->buf;
    uint8_t *dst = (uint8_t *)out;

    for (;;) {
        uint64_t irq = spinlock_irq_save(&p->lock);
        if (p->count > 0U) {
            size_t n = (p->count < count) ? p->count : count;
            for (size_t i = 0; i < n; i++) {
                dst[i] = p->data[p->tail];
                p->tail = (p->tail + 1U) % PIPE_CAPACITY;
            }
            p->count -= n;
            spinlock_irq_restore(&p->lock, irq);
            return (int64_t)n;
        }

        bool has_writers = (p->writers > 0U);
        spinlock_irq_restore(&p->lock, irq);

        if (!has_writers) {
            return 0; /* EOF */
        }

        if (sched_has_pending_fatal_signal()) {
            return -EINTR;
        }

        sched_yield();
    }
}

static int64_t pipe_write(struct vfs_node *node, uint64_t offset, const void *in, size_t count)
{
    (void)offset;
    if (count == 0) { return 0; }

    struct pipe_endpoint *ep = (struct pipe_endpoint *)node->fs_data;
    if (ep == NULL || !ep->is_write) { return -EBADF; }

    struct pipe_buffer *p = ep->buf;
    const uint8_t *src = (const uint8_t *)in;
    size_t written = 0;

    while (written < count) {
        uint64_t irq = spinlock_irq_save(&p->lock);
        if (p->readers == 0U) {
            spinlock_irq_restore(&p->lock, irq);
            (void)sched_send_signal((int)sched_current_tid(), SIGPIPE);
            return (written > 0U) ? (int64_t)written : -EPIPE;
        }

        size_t space = PIPE_CAPACITY - p->count;
        if (space > 0U) {
            size_t chunk = count - written;
            if (chunk > space) { chunk = space; }
            for (size_t i = 0; i < chunk; i++) {
                p->data[p->head] = src[written + i];
                p->head = (p->head + 1U) % PIPE_CAPACITY;
            }
            p->count += chunk;
            written += chunk;
            spinlock_irq_restore(&p->lock, irq);
            continue;
        }

        spinlock_irq_restore(&p->lock, irq);

        if (sched_has_pending_fatal_signal()) {
            return (written > 0U) ? (int64_t)written : -EINTR;
        }

        sched_yield();
    }

    return (int64_t)written;
}

static void pipe_release(struct vfs_node *node)
{
    struct pipe_endpoint *ep = (struct pipe_endpoint *)node->fs_data;
    if (ep != NULL) {
        struct pipe_buffer *p = ep->buf;
        if (p != NULL) {
            uint64_t irq = spinlock_irq_save(&p->lock);
            if (ep->is_write && p->writers > 0U) {
                p->writers--;
            } else if (!ep->is_write && p->readers > 0U) {
                p->readers--;
            }
            spinlock_irq_restore(&p->lock, irq);
            pipe_buffer_maybe_free(p);
        }
        kfree(ep);
    }
    kfree(node);
}

static int pipe_poll(struct vfs_node *node, uint32_t events)
{
    struct pipe_endpoint *ep = (struct pipe_endpoint *)node->fs_data;
    if (ep == NULL || ep->buf == NULL) { return 0x0008; }
    struct pipe_buffer *p = ep->buf;
    int rev = 0;

    uint64_t irq = spinlock_irq_save(&p->lock);
    if (!ep->is_write) {
        if ((events & 0x0001U) != 0U && p->count > 0U) { rev |= 0x0001; }
        if (p->writers == 0U) {
            rev |= 0x0010;
            if ((events & 0x0001U) != 0U) { rev |= 0x0001; }
        }
    } else {
        if (p->readers == 0U) {
            rev |= 0x0008;
        } else if ((events & 0x0004U) != 0U && p->count < PIPE_CAPACITY) {
            rev |= 0x0004;
        }
    }
    spinlock_irq_restore(&p->lock, irq);
    return rev;
}

static const struct vfs_ops pipe_ops = {
    .read = pipe_read,
    .write = pipe_write,
    .poll = pipe_poll,
    .release = pipe_release
};

static struct vfs_node *alloc_pipe_node(struct pipe_buffer *buf, bool is_write)
{
    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    if (node == NULL) { return NULL; }

    struct pipe_endpoint *ep = (struct pipe_endpoint *)kcalloc(1U, sizeof(struct pipe_endpoint));
    if (ep == NULL) { kfree(node); return NULL; }

    ep->buf = buf;
    ep->is_write = is_write;

    node->ino = 0xFFFFFFFDULL;
    node->type = VFS_TYPE_PIPE;
    node->mode = 0600U;
    node->nlink = 1U;
    node->refcount = 1U;
    node->ops = &pipe_ops;
    node->fs_data = ep;
    return node;
}

int pipe_create(struct vfs_fd_table *table, int out_fds[2])
{
    if (table == NULL || out_fds == NULL) {
        return -EINVAL;
    }

    struct pipe_buffer *buf = (struct pipe_buffer *)kcalloc(1U, sizeof(struct pipe_buffer));
    if (buf == NULL) { return -ENOMEM; }

    spinlock_init(&buf->lock);
    buf->readers = 1U;
    buf->writers = 1U;

    struct vfs_node *rnode = alloc_pipe_node(buf, false);
    if (rnode == NULL) { kfree(buf); return -ENOMEM; }

    struct vfs_node *wnode = alloc_pipe_node(buf, true);
    if (wnode == NULL) {
        buf->writers = 0U;
        vfs_node_unref(rnode);
        return -ENOMEM;
    }

    int rfd = vfs_install_vnode_fd(table, rnode, VFS_O_RDONLY);
    if (rfd < 0) {
        vfs_node_unref(rnode);
        vfs_node_unref(wnode);
        return rfd;
    }

    int wfd = vfs_install_vnode_fd(table, wnode, VFS_O_WRONLY);
    if (wfd < 0) {
        (void)vfs_close(table, rfd);
        vfs_node_unref(rnode);
        vfs_node_unref(wnode);
        return wfd;
    }

    /* Transfer ownership from creation ref to the installed VFS files. */
    vfs_node_unref(rnode);
    vfs_node_unref(wnode);

    out_fds[0] = rfd;
    out_fds[1] = wfd;
    return 0;
}
