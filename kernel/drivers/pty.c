/*
 * EagleOS v0.18.0 — Unix98 Pseudoterminal (PTY) Subsystem
 * Implements /dev/ptmx master allocation, /dev/pts/0..7 slave nodes, full line discipline
 * (ICANON, ECHO, ISIG, ICRNL, OPOST/ONLCR, VMIN/VTIME), TIOCGWINSZ/TIOCSWINSZ + SIGWINCH,
 * and foreground process-group Ctrl+C (SIGINT) delivery.
 */
#include <eagleos/pty.h>
#include <eagleos/errno.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PTY_RING_CAP  4096U
#define PTY_LINE_CAP  512U

struct pty_ring {
    uint8_t  data[PTY_RING_CAP];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
};

struct pty_pair {
    bool     allocated;
    bool     locked;
    uint32_t index;
    bool     master_open;
    bool     slave_open;
    bool     slave_ever_opened;

    spinlock_t lock;
    struct pty_ring m2s;
    struct pty_ring s2m;

    uint8_t  canon_buf[PTY_LINE_CAP];
    uint32_t canon_len;
    bool     pending_eof;

    uint32_t c_lflag;
    uint32_t c_oflag;
    uint32_t c_iflag;
    uint8_t  vmin;
    uint8_t  vtime;
    int      fg_pgid;
    struct eagleos_winsize winsize;

    struct vfs_node master_node;
    struct vfs_node slave_node;
};

static struct pty_pair ptys[PTY_MAX_PAIRS];
static spinlock_t pty_table_lock = SPINLOCK_INIT;
static bool pty_ready = false;

static const struct vfs_ops pty_master_ops;
static const struct vfs_ops pty_slave_ops;

static bool ring_push_byte(struct pty_ring *r, uint8_t b)
{
    if (r->count >= PTY_RING_CAP) { return false; }
    r->data[r->head] = b;
    r->head = (r->head + 1U) % PTY_RING_CAP;
    r->count++;
    return true;
}

static bool ring_pop_byte(struct pty_ring *r, uint8_t *out)
{
    if (r->count == 0U) { return false; }
    *out = r->data[r->tail];
    r->tail = (r->tail + 1U) % PTY_RING_CAP;
    r->count--;
    return true;
}

static void pty_echo_s2m_locked(struct pty_pair *p, uint8_t ch)
{
    if ((p->c_lflag & EAGLEOS_ECHO) == 0U) { return; }
    if (ch == '\n' && (p->c_oflag & EAGLEOS_OPOST) != 0U && (p->c_oflag & EAGLEOS_ONLCR) != 0U) {
        (void)ring_push_byte(&p->s2m, '\r');
    }
    (void)ring_push_byte(&p->s2m, ch);
}

static void pty_maybe_free_locked(struct pty_pair *p)
{
    if (!p->master_open && !p->slave_open &&
        p->master_node.refcount == 0U && p->slave_node.refcount == 0U) {
        p->allocated = false;
        p->locked = true;
    }
}

static int64_t pty_master_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)off;
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }

    uint8_t *dst = (uint8_t *)buf;
    for (;;) {
        size_t got = 0U;
        uint64_t irq = spinlock_irq_save(&p->lock);
        while (got < count && p->s2m.count > 0U) {
            (void)ring_pop_byte(&p->s2m, &dst[got]);
            got++;
        }
        bool slave_gone = p->slave_ever_opened && !p->slave_open;
        spinlock_irq_restore(&p->lock, irq);

        if (got > 0U) { return (int64_t)got; }
        if (slave_gone) { return 0; }
        if (sched_has_pending_fatal_signal()) { return -EINTR; }
        sched_wait_console();
    }
}

static int64_t pty_master_write(struct vfs_node *node, uint64_t off, const void *buf, size_t count)
{
    (void)off;
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }

    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0U;
    int sig_target = 0;

    uint64_t irq = spinlock_irq_save(&p->lock);
    for (size_t i = 0U; i < count; i++) {
        uint8_t ch = src[i];
        if (ch == '\r' && (p->c_iflag & EAGLEOS_ICRNL) != 0U) {
            ch = '\n';
        }

        if ((p->c_lflag & EAGLEOS_ISIG) != 0U && ch == 0x03U) {
            p->canon_len = 0U;
            p->m2s.head = p->m2s.tail = p->m2s.count = 0U;
            if ((p->c_lflag & EAGLEOS_ECHO) != 0U) {
                (void)ring_push_byte(&p->s2m, '^');
                (void)ring_push_byte(&p->s2m, 'C');
                if ((p->c_oflag & EAGLEOS_ONLCR) != 0U) { (void)ring_push_byte(&p->s2m, '\r'); }
                (void)ring_push_byte(&p->s2m, '\n');
            }
            sig_target = p->fg_pgid;
            written++;
            continue;
        }

        if ((p->c_lflag & EAGLEOS_ICANON) != 0U) {
            if (ch == 0x04U) {
                if (p->canon_len > 0U) {
                    for (uint32_t k = 0U; k < p->canon_len; k++) {
                        (void)ring_push_byte(&p->m2s, p->canon_buf[k]);
                    }
                    p->canon_len = 0U;
                } else {
                    p->pending_eof = true;
                }
                written++;
                continue;
            }
            if (ch == '\b' || ch == 0x7FU) {
                if (p->canon_len > 0U) {
                    p->canon_len--;
                    if ((p->c_lflag & EAGLEOS_ECHO) != 0U) {
                        (void)ring_push_byte(&p->s2m, '\b');
                        (void)ring_push_byte(&p->s2m, ' ');
                        (void)ring_push_byte(&p->s2m, '\b');
                    }
                }
                written++;
                continue;
            }
            if (p->canon_len + 1U < PTY_LINE_CAP) {
                p->canon_buf[p->canon_len++] = ch;
                pty_echo_s2m_locked(p, ch);
            }
            if (ch == '\n') {
                for (uint32_t k = 0U; k < p->canon_len; k++) {
                    (void)ring_push_byte(&p->m2s, p->canon_buf[k]);
                }
                p->canon_len = 0U;
            }
            written++;
        } else {
            if (!ring_push_byte(&p->m2s, ch)) { break; }
            pty_echo_s2m_locked(p, ch);
            written++;
        }
    }
    spinlock_irq_restore(&p->lock, irq);

    if (sig_target > 0) {
        (void)sched_send_signal(-sig_target, SIGINT);
    }
    sched_wake_console();
    return (int64_t)written;
}

static int pty_master_poll(struct vfs_node *node, uint32_t events)
{
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL) { return 0; }
    int rev = 0;
    uint64_t irq = spinlock_irq_save(&p->lock);
    if ((events & EAGLEOS_POLLIN) != 0U && p->s2m.count > 0U) {
        rev |= EAGLEOS_POLLIN;
    }
    if ((events & EAGLEOS_POLLOUT) != 0U && p->m2s.count < PTY_RING_CAP) {
        rev |= EAGLEOS_POLLOUT;
    }
    if (p->slave_ever_opened && !p->slave_open && p->s2m.count == 0U) {
        rev |= EAGLEOS_POLLHUP;
    }
    spinlock_irq_restore(&p->lock, irq);
    return rev;
}

static void pty_master_release(struct vfs_node *node)
{
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL) { return; }
    int pg = 0;
    uint64_t tirq = spinlock_irq_save(&pty_table_lock);
    uint64_t irq = spinlock_irq_save(&p->lock);
    p->master_open = false;
    pg = p->fg_pgid;
    pty_maybe_free_locked(p);
    spinlock_irq_restore(&p->lock, irq);
    spinlock_irq_restore(&pty_table_lock, tirq);

    if (pg > 0) {
        (void)sched_send_signal(-pg, SIGHUP);
    }
    sched_wake_console();
}

static int64_t pty_slave_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)off;
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }

    uint8_t *dst = (uint8_t *)buf;
    bool has_deadline = false;
    uint64_t deadline_tick = 0ULL;

    for (;;) {
        size_t got = 0U;
        bool eof_now = false;
        bool master_gone = false;
        bool noncanon = false;
        uint8_t vmin = 1U;
        uint8_t vtime = 0U;

        uint64_t irq = spinlock_irq_save(&p->lock);
        noncanon = ((p->c_lflag & EAGLEOS_ICANON) == 0U);
        vmin  = p->vmin;
        vtime = p->vtime;

        if (!noncanon) {
            while (got < count && p->m2s.count > 0U) {
                uint8_t b = 0U;
                (void)ring_pop_byte(&p->m2s, &b);
                dst[got++] = b;
                if (b == '\n') { break; }
            }
            if (got == 0U && p->pending_eof) {
                p->pending_eof = false;
                eof_now = true;
            }
        } else {
            while (got < count && p->m2s.count > 0U) {
                (void)ring_pop_byte(&p->m2s, &dst[got]);
                got++;
            }
        }
        master_gone = !p->master_open;
        spinlock_irq_restore(&p->lock, irq);

        if (got > 0U) { return (int64_t)got; }
        if (eof_now || master_gone) { return 0; }

        if (noncanon && vmin == 0U) {
            if (vtime == 0U) { return 0; }
            uint64_t now = timer_get_ticks();
            if (!has_deadline) {
                uint64_t ticks = ((uint64_t)vtime * TIMER_HZ + 9ULL) / 10ULL;
                if (ticks == 0ULL) { ticks = 1ULL; }
                deadline_tick = now + ticks;
                has_deadline = true;
            } else if (now >= deadline_tick) {
                return 0;
            }
        }

        if (sched_has_pending_fatal_signal()) { return -EINTR; }
        if (has_deadline) {
            sched_wait_console_timeout(deadline_tick, true);
        } else {
            sched_wait_console();
        }
    }
}

static int64_t pty_slave_write(struct vfs_node *node, uint64_t off, const void *buf, size_t count)
{
    (void)off;
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0U;

    while (done < count) {
        bool pushed_any = false;
        bool master_gone = false;

        uint64_t irq = spinlock_irq_save(&p->lock);
        if (!p->master_open) {
            master_gone = true;
        } else {
            bool onlcr = ((p->c_oflag & EAGLEOS_OPOST) != 0U) &&
                         ((p->c_oflag & EAGLEOS_ONLCR) != 0U);
            while (done < count) {
                uint8_t ch = src[done];
                uint32_t need = (onlcr && ch == '\n') ? 2U : 1U;
                if (p->s2m.count + need > PTY_RING_CAP) { break; }
                if (onlcr && ch == '\n') { (void)ring_push_byte(&p->s2m, '\r'); }
                (void)ring_push_byte(&p->s2m, ch);
                done++;
                pushed_any = true;
            }
        }
        spinlock_irq_restore(&p->lock, irq);

        if (pushed_any) { sched_wake_console(); }
        if (master_gone) { return (done > 0U) ? (int64_t)done : -EIO; }
        if (done < count) {
            if (sched_has_pending_fatal_signal()) {
                return (done > 0U) ? (int64_t)done : -EINTR;
            }
            sched_wait_console_timeout(timer_get_ticks() + 2ULL, true);
        }
    }
    return (int64_t)done;
}

static int pty_slave_poll(struct vfs_node *node, uint32_t events)
{
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL) { return 0; }
    int rev = 0;
    uint64_t irq = spinlock_irq_save(&p->lock);
    if ((events & EAGLEOS_POLLIN) != 0U && (p->m2s.count > 0U || p->pending_eof)) {
        rev |= EAGLEOS_POLLIN;
    }
    if ((events & EAGLEOS_POLLOUT) != 0U && p->s2m.count < PTY_RING_CAP) {
        rev |= EAGLEOS_POLLOUT;
    }
    if (!p->master_open) {
        rev |= EAGLEOS_POLLHUP;
    }
    spinlock_irq_restore(&p->lock, irq);
    return rev;
}

static int pty_slave_open(struct vfs_node *node, uint32_t flags, struct vfs_node **replace_out)
{
    (void)flags;
    if (replace_out != NULL) { *replace_out = NULL; }
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL) { return -ENODEV; }

    uint64_t tirq = spinlock_irq_save(&pty_table_lock);
    uint64_t irq = spinlock_irq_save(&p->lock);
    if (!p->allocated || p->locked) {
        spinlock_irq_restore(&p->lock, irq);
        spinlock_irq_restore(&pty_table_lock, tirq);
        return -EIO;
    }
    p->slave_open = true;
    p->slave_ever_opened = true;
    spinlock_irq_restore(&p->lock, irq);
    spinlock_irq_restore(&pty_table_lock, tirq);
    return 0;
}

static void pty_slave_release(struct vfs_node *node)
{
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    if (p == NULL) { return; }
    uint64_t tirq = spinlock_irq_save(&pty_table_lock);
    uint64_t irq = spinlock_irq_save(&p->lock);
    p->slave_open = false;
    pty_maybe_free_locked(p);
    spinlock_irq_restore(&p->lock, irq);
    spinlock_irq_restore(&pty_table_lock, tirq);
    sched_wake_console();
}

static const struct vfs_ops pty_master_ops = {
    .read    = pty_master_read,
    .write   = pty_master_write,
    .poll    = pty_master_poll,
    .release = pty_master_release
};

static const struct vfs_ops pty_slave_ops = {
    .read    = pty_slave_read,
    .write   = pty_slave_write,
    .poll    = pty_slave_poll,
    .open    = pty_slave_open,
    .release = pty_slave_release
};

void pty_init(void)
{
    spinlock_init(&pty_table_lock);
    memset(ptys, 0, sizeof(ptys));
    for (uint32_t i = 0U; i < PTY_MAX_PAIRS; i++) {
        ptys[i].index = i;
        ptys[i].locked = true;
        spinlock_init(&ptys[i].lock);
    }
    pty_ready = true;
}

int pty_open_ptmx(struct vfs_node *ptmx_node, uint32_t flags, struct vfs_node **out_master)
{
    (void)ptmx_node; (void)flags;
    if (!pty_ready || out_master == NULL) { return -ENODEV; }

    uint64_t tirq = spinlock_irq_save(&pty_table_lock);
    struct pty_pair *found = NULL;
    for (uint32_t i = 0U; i < PTY_MAX_PAIRS; i++) {
        if (!ptys[i].allocated) {
            found = &ptys[i];
            break;
        }
    }
    if (found == NULL) {
        spinlock_irq_restore(&pty_table_lock, tirq);
        return -ENOSPC;
    }

    uint32_t idx = found->index;
    memset(found, 0, sizeof(*found));
    found->allocated   = true;
    found->locked      = true;
    found->index       = idx;
    found->master_open = true;
    found->slave_open  = false;
    spinlock_init(&found->lock);

    found->c_lflag = EAGLEOS_ISIG | EAGLEOS_ICANON | EAGLEOS_ECHO;
    found->c_oflag = EAGLEOS_OPOST | EAGLEOS_ONLCR;
    found->c_iflag = EAGLEOS_ICRNL;
    found->vmin    = 1U;
    found->vtime   = 0U;
    found->fg_pgid = 0;
    found->winsize.ws_row = 24U;
    found->winsize.ws_col = 80U;

    found->master_node.ino      = 0xFFFFF000ULL + idx;
    found->master_node.type     = VFS_TYPE_CHARDEV;
    found->master_node.mode     = 0666U;
    found->master_node.nlink    = 1U;
    found->master_node.refcount = 1U;
    found->master_node.ops      = &pty_master_ops;
    found->master_node.fs_data  = found;

    found->slave_node.ino       = 0xFFFFF100ULL + idx;
    found->slave_node.type      = VFS_TYPE_CHARDEV;
    found->slave_node.mode      = 0620U;
    found->slave_node.nlink     = 1U;
    found->slave_node.refcount  = 0U;
    found->slave_node.ops       = &pty_slave_ops;
    found->slave_node.fs_data   = found;

    spinlock_irq_restore(&pty_table_lock, tirq);
    *out_master = &found->master_node;
    return 0;
}

int pty_pts_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    (void)dir;
    if (!pty_ready || name == NULL || out == NULL) { return -EINVAL; }
    if (name[0] < '0' || name[0] > '9' || name[1] != '\0') { return -ENOENT; }
    uint32_t idx = (uint32_t)(name[0] - '0');
    if (idx >= PTY_MAX_PAIRS) { return -ENOENT; }

    uint64_t tirq = spinlock_irq_save(&pty_table_lock);
    if (!ptys[idx].allocated) {
        spinlock_irq_restore(&pty_table_lock, tirq);
        return -ENOENT;
    }
    vfs_node_ref(&ptys[idx].slave_node);
    *out = &ptys[idx].slave_node;
    spinlock_irq_restore(&pty_table_lock, tirq);
    return 0;
}

int pty_pts_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    (void)dir;
    if (!pty_ready || out == NULL) { return -EINVAL; }
    size_t seen = 0U;
    uint64_t tirq = spinlock_irq_save(&pty_table_lock);
    for (uint32_t i = 0U; i < PTY_MAX_PAIRS; i++) {
        if (!ptys[i].allocated) { continue; }
        if (seen == index) {
            out->ino  = ptys[i].slave_node.ino;
            out->type = VFS_TYPE_CHARDEV;
            out->mode = ptys[i].slave_node.mode;
            out->size = 0U;
            out->name[0] = (char)('0' + (char)i);
            out->name[1] = '\0';
            spinlock_irq_restore(&pty_table_lock, tirq);
            return 0;
        }
        seen++;
    }
    spinlock_irq_restore(&pty_table_lock, tirq);
    return -ENOENT;
}

bool pty_is_node(const struct vfs_node *node)
{
    if (node == NULL) { return false; }
    return (node->ops == &pty_master_ops) || (node->ops == &pty_slave_ops);
}

bool pty_is_slave_node(const struct vfs_node *node)
{
    if (node == NULL) { return false; }
    return (node->ops == &pty_slave_ops);
}

int64_t pty_handle_ioctl(struct vfs_node *node, uint32_t req, uint64_t user_arg,
                         int (*copy_in)(void *dst, uint64_t src, size_t len),
                         int (*copy_out)(uint64_t dst, const void *src, size_t len))
{
    if (!pty_is_node(node) || node->fs_data == NULL) { return -ENOTTY; }
    struct pty_pair *p = (struct pty_pair *)node->fs_data;
    bool is_master = (node->ops == &pty_master_ops);

    switch (req) {
        case EAGLEOS_TIOCGPTN: {
            if (!is_master) { return -ENOTTY; }
            uint32_t idx = p->index;
            return copy_out(user_arg, &idx, sizeof(idx));
        }
        case EAGLEOS_TIOCSPTLCK: {
            if (!is_master) { return -ENOTTY; }
            int lk = 0;
            int rc = copy_in(&lk, user_arg, sizeof(lk));
            if (rc < 0) { return rc; }
            uint64_t irq = spinlock_irq_save(&p->lock);
            p->locked = (lk != 0);
            spinlock_irq_restore(&p->lock, irq);
            return 0;
        }
        case EAGLEOS_TIOCSCTTY: {
            uint64_t irq = spinlock_irq_save(&p->lock);
            if (p->fg_pgid == 0) {
                int pg = sched_getpgid(0);
                p->fg_pgid = (pg > 0) ? pg : (int)sched_current_pid();
            }
            spinlock_irq_restore(&p->lock, irq);
            return 0;
        }
        case EAGLEOS_TCGETS: {
            struct eagleos_termios t;
            memset(&t, 0, sizeof(t));
            uint64_t irq = spinlock_irq_save(&p->lock);
            t.c_lflag = p->c_lflag;
            t.c_oflag = p->c_oflag;
            t.c_iflag = p->c_iflag;
            t.c_cc_vtime_vmin = EAGLEOS_TERMIOS_EXT |
                                (uint32_t)p->vmin |
                                ((uint32_t)p->vtime << 8);
            spinlock_irq_restore(&p->lock, irq);
            return copy_out(user_arg, &t, sizeof(t));
        }
        case EAGLEOS_TCSETS:
        case EAGLEOS_TCSETSW:
        case EAGLEOS_TCSETSF: {
            struct eagleos_termios t;
            int rc = copy_in(&t, user_arg, sizeof(t));
            if (rc < 0) { return rc; }
            uint64_t irq = spinlock_irq_save(&p->lock);
            p->c_lflag = t.c_lflag & (EAGLEOS_ISIG | EAGLEOS_ICANON | EAGLEOS_ECHO);
            if ((t.c_cc_vtime_vmin & EAGLEOS_TERMIOS_EXT) != 0U) {
                p->c_oflag = t.c_oflag & (EAGLEOS_OPOST | EAGLEOS_ONLCR);
                p->c_iflag = t.c_iflag & EAGLEOS_ICRNL;
                p->vmin    = (uint8_t)(t.c_cc_vtime_vmin & 0xFFU);
                p->vtime   = (uint8_t)((t.c_cc_vtime_vmin >> 8) & 0xFFU);
            }
            if (req == EAGLEOS_TCSETSF) {
                p->m2s.head = p->m2s.tail = p->m2s.count = 0U;
                p->canon_len = 0U;
            }
            spinlock_irq_restore(&p->lock, irq);
            return 0;
        }
        case EAGLEOS_TIOCGPGRP: {
            uint64_t irq = spinlock_irq_save(&p->lock);
            int pg = p->fg_pgid;
            spinlock_irq_restore(&p->lock, irq);
            return copy_out(user_arg, &pg, sizeof(pg));
        }
        case EAGLEOS_TIOCSPGRP: {
            int pg = 0;
            int rc = copy_in(&pg, user_arg, sizeof(pg));
            if (rc < 0) { return rc; }
            if (pg < 0) { return -EINVAL; }
            uint64_t irq = spinlock_irq_save(&p->lock);
            p->fg_pgid = pg;
            spinlock_irq_restore(&p->lock, irq);
            return 0;
        }
        case EAGLEOS_TIOCGWINSZ: {
            struct eagleos_winsize ws;
            uint64_t irq = spinlock_irq_save(&p->lock);
            ws = p->winsize;
            spinlock_irq_restore(&p->lock, irq);
            return copy_out(user_arg, &ws, sizeof(ws));
        }
        case EAGLEOS_TIOCSWINSZ: {
            struct eagleos_winsize ws;
            int rc = copy_in(&ws, user_arg, sizeof(ws));
            if (rc < 0) { return rc; }
            int pg = 0;
            bool changed = false;
            uint64_t irq = spinlock_irq_save(&p->lock);
            if (ws.ws_row > 0U && ws.ws_col > 0U) {
                changed = (ws.ws_row != p->winsize.ws_row) || (ws.ws_col != p->winsize.ws_col);
                p->winsize = ws;
                pg = p->fg_pgid;
            }
            spinlock_irq_restore(&p->lock, irq);
            if (changed && pg > 0) {
                (void)sched_send_signal(-pg, SIGWINCH);
            }
            return 0;
        }
        default:
            return -ENOTTY;
    }
}

size_t pty_active_count(void)
{
    if (!pty_ready) { return 0U; }
    size_t c = 0U;
    uint64_t tirq = spinlock_irq_save(&pty_table_lock);
    for (uint32_t i = 0U; i < PTY_MAX_PAIRS; i++) {
        if (ptys[i].allocated) { c++; }
    }
    spinlock_irq_restore(&pty_table_lock, tirq);
    return c;
}
