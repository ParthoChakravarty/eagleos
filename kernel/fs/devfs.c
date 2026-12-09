#include <eagleos/devfs.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/framebuffer.h>
#include <eagleos/hda.h>
#include <eagleos/pty.h>
#include <eagleos/random.h>
#include <eagleos/keyboard.h>
#include <eagleos/mouse.h>
#include <eagleos/sched.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>

#include <stddef.h>
#include <stdint.h>

/* ---- /dev/null & /dev/zero ---- */
static int64_t dev_null_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)node; (void)off; (void)buf; (void)count;
    return 0;
}

static int64_t dev_null_write(struct vfs_node *node, uint64_t off, const void *buf, size_t count)
{
    (void)node; (void)off; (void)buf;
    return (int64_t)count;
}

static int64_t dev_zero_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)node; (void)off;
    memset(buf, 0, count);
    return (int64_t)count;
}

static const struct vfs_ops dev_null_ops = {
    .read = dev_null_read,
    .write = dev_null_write
};

static const struct vfs_ops dev_zero_ops = {
    .read = dev_zero_read,
    .write = dev_null_write
};

static struct vfs_node dev_null_node = {
    .ino = 0xFFFFFFF0ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_null_ops
};

static struct vfs_node dev_zero_node = {
    .ino = 0xFFFFFFF1ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_zero_ops
};

/* ---- /dev/fb0 ---- */
static int64_t dev_fb0_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)node; (void)off; (void)buf; (void)count;
    return -EINVAL;
}

static int64_t dev_fb0_write(struct vfs_node *node, uint64_t off, const void *buf, size_t count)
{
    (void)node; (void)off; (void)buf; (void)count;
    return -EINVAL;
}

static const struct vfs_ops dev_fb0_ops = {
    .read = dev_fb0_read,
    .write = dev_fb0_write
};

static struct vfs_node dev_fb0_node = {
    .ino = 0xFFFFFFF2ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0660U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_fb0_ops
};

bool devfs_is_fb_node(const struct vfs_node *node)
{
    return node == &dev_fb0_node;
}

/* ---- /dev/input/mouse0 ---- */
static int64_t dev_mouse0_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)node; (void)off;
    if (buf == NULL || count < sizeof(struct eagleos_mouse_event)) {
        return -EINVAL;
    }
    size_t max_ev = count / sizeof(struct eagleos_mouse_event);
    struct eagleos_mouse_event *out = (struct eagleos_mouse_event *)buf;

    for (;;) {
        size_t got = mouse_read_events(out, max_ev);
        if (got > 0U) {
            return (int64_t)(got * sizeof(struct eagleos_mouse_event));
        }
        if (sched_has_pending_fatal_signal()) {
            return -EINTR;
        }
        sched_wait_console();
    }
}

static int dev_mouse0_poll(struct vfs_node *node, uint32_t events)
{
    (void)node;
    int rev = 0;
    if ((events & EAGLEOS_POLLIN) != 0U && mouse_has_events()) {
        rev |= EAGLEOS_POLLIN;
    }
    return rev;
}

static const struct vfs_ops dev_mouse0_ops = {
    .read = dev_mouse0_read,
    .poll = dev_mouse0_poll
};

static struct vfs_node dev_mouse0_node = {
    .ino = 0xFFFFFFF4ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0444U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_mouse0_ops
};

/* ---- /dev/input/kbd0 ---- */
static int64_t dev_kbd0_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)node; (void)off;
    if (buf == NULL || count < sizeof(struct eagleos_key_event)) {
        return -EINVAL;
    }
    size_t max_ev = count / sizeof(struct eagleos_key_event);
    struct eagleos_key_event *out = (struct eagleos_key_event *)buf;

    for (;;) {
        size_t got = keyboard_read_raw_events(out, max_ev);
        if (got > 0U) {
            return (int64_t)(got * sizeof(struct eagleos_key_event));
        }
        if (sched_has_pending_fatal_signal()) {
            return -EINTR;
        }
        sched_wait_console();
    }
}

static int dev_kbd0_poll(struct vfs_node *node, uint32_t events)
{
    (void)node;
    int rev = 0;
    if ((events & EAGLEOS_POLLIN) != 0U && keyboard_has_raw_events()) {
        rev |= EAGLEOS_POLLIN;
    }
    return rev;
}

static const struct vfs_ops dev_kbd0_ops = {
    .read = dev_kbd0_read,
    .poll = dev_kbd0_poll
};

static struct vfs_node dev_kbd0_node = {
    .ino = 0xFFFFFFF5ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0444U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_kbd0_ops
};


/* ---- /dev/audio ---- */
static int64_t dev_audio_write(struct vfs_node *node, uint64_t off, const void *buf, size_t count)
{
    (void)node; (void)off;
    return hda_write_pcm(buf, count, false);
}

static int dev_audio_poll(struct vfs_node *node, uint32_t events)
{
    (void)node;
    int rev = 0;
    if ((events & EAGLEOS_POLLOUT) != 0U && hda_can_write()) {
        rev |= EAGLEOS_POLLOUT;
    }
    return rev;
}

static const struct vfs_ops dev_audio_ops = {
    .write = dev_audio_write,
    .poll  = dev_audio_poll
};

static struct vfs_node dev_audio_node = {
    .ino = 0xFFFFFFF6ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_audio_ops
};

/* ---- /dev/input directory ---- */
static struct vfs_node devfs_root_node;

static int dev_input_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL) { return -EINVAL; }
    if (strcmp(name, ".") == 0) {
        vfs_node_ref(dir);
        *out = dir;
        return 0;
    }
    if (strcmp(name, "..") == 0) {
        vfs_node_ref(&devfs_root_node);
        *out = &devfs_root_node;
        return 0;
    }
    if (strcmp(name, "mouse0") == 0) {
        vfs_node_ref(&dev_mouse0_node);
        *out = &dev_mouse0_node;
        return 0;
    }
    if (strcmp(name, "kbd0") == 0) {
        vfs_node_ref(&dev_kbd0_node);
        *out = &dev_kbd0_node;
        return 0;
    }
    return -ENOENT;
}

static int dev_input_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) { return -EINVAL; }
    switch (index) {
        case 0:
            out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = 2;
            strlcpy(out->name, ".", sizeof(out->name));
            return 0;
        case 1:
            out->ino = devfs_root_node.ino; out->type = VFS_TYPE_DIR; out->mode = 0755U; out->size = 5;
            strlcpy(out->name, "..", sizeof(out->name));
            return 0;
        case 2:
            out->ino = dev_mouse0_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0444U; out->size = 0;
            strlcpy(out->name, "mouse0", sizeof(out->name));
            return 0;
        case 3:
            out->ino = dev_kbd0_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0444U; out->size = 0;
            strlcpy(out->name, "kbd0", sizeof(out->name));
            return 0;
        default:
            return -ENOENT;
    }
}

static const struct vfs_ops dev_input_dir_ops = {
    .lookup = dev_input_lookup,
    .readdir = dev_input_readdir
};

static struct vfs_node dev_input_dir_node = {
    .ino = 0xFFFFFFE1ULL,
    .type = VFS_TYPE_DIR,
    .mode = 0755U,
    .size = 2,
    .nlink = 2U,
    .refcount = 1U,
    .ops = &dev_input_dir_ops
};

static int dev_shm_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL) { return -EINVAL; }
    if (strcmp(name, ".") == 0) { vfs_node_ref(dir); *out = dir; return 0; }
    if (strcmp(name, "..") == 0) { vfs_node_ref(&devfs_root_node); *out = &devfs_root_node; return 0; }
    return -ENOENT;
}

static int dev_shm_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) { return -EINVAL; }
    if (index == 0U) {
        out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = 0;
        strlcpy(out->name, ".", sizeof(out->name));
        return 0;
    }
    if (index == 1U) {
        out->ino = devfs_root_node.ino; out->type = VFS_TYPE_DIR; out->mode = 0755U; out->size = 6;
        strlcpy(out->name, "..", sizeof(out->name));
        return 0;
    }
    return -ENOENT;
}

static const struct vfs_ops dev_shm_dir_ops = {
    .lookup = dev_shm_lookup,
    .readdir = dev_shm_readdir
};

static struct vfs_node dev_shm_dir_node = {
    .ino = 0xFFFFFFE2ULL,
    .type = VFS_TYPE_DIR,
    .mode = 0777U,
    .size = 0,
    .nlink = 2U,
    .refcount = 1U,
    .ops = &dev_shm_dir_ops
};



/* ---- /dev/urandom & /dev/random ---- */
static int64_t dev_random_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)node; (void)off;
    if (buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }
    random_bytes(buf, count);
    return (int64_t)count;
}

static int64_t dev_random_write(struct vfs_node *node, uint64_t off, const void *buf, size_t count)
{
    (void)node; (void)off;
    if (buf == NULL) { return -EINVAL; }
    size_t mix = (count > 512U) ? 512U : count;
    random_add_entropy(buf, mix);
    return (int64_t)count;
}

static int dev_random_poll(struct vfs_node *node, uint32_t events)
{
    (void)node;
    int rev = 0;
    if ((events & EAGLEOS_POLLIN) != 0U)  { rev |= EAGLEOS_POLLIN; }
    if ((events & EAGLEOS_POLLOUT) != 0U) { rev |= EAGLEOS_POLLOUT; }
    return rev;
}

static const struct vfs_ops dev_random_ops = {
    .read  = dev_random_read,
    .write = dev_random_write,
    .poll  = dev_random_poll
};

static struct vfs_node dev_urandom_node = {
    .ino = 0xFFFFFFF8ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_random_ops
};

static struct vfs_node dev_random_node = {
    .ino = 0xFFFFFFF9ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_random_ops
};

/* ---- /dev/ptmx & /dev/pts ---- */
static const struct vfs_ops dev_ptmx_ops = {
    .open = pty_open_ptmx
};

static struct vfs_node dev_ptmx_node = {
    .ino = 0xFFFFFFF7ULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &dev_ptmx_ops
};

static int dev_pts_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL) { return -EINVAL; }
    if (strcmp(name, ".") == 0) { vfs_node_ref(dir); *out = dir; return 0; }
    if (strcmp(name, "..") == 0) { vfs_node_ref(&devfs_root_node); *out = &devfs_root_node; return 0; }
    return pty_pts_lookup(dir, name, out);
}

static int dev_pts_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) { return -EINVAL; }
    if (index == 0U) {
        out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = 0;
        strlcpy(out->name, ".", sizeof(out->name));
        return 0;
    }
    if (index == 1U) {
        out->ino = devfs_root_node.ino; out->type = VFS_TYPE_DIR; out->mode = 0755U; out->size = 0;
        strlcpy(out->name, "..", sizeof(out->name));
        return 0;
    }
    return pty_pts_readdir(dir, index - 2U, out);
}

static const struct vfs_ops dev_pts_dir_ops = {
    .lookup = dev_pts_lookup,
    .readdir = dev_pts_readdir
};

static struct vfs_node dev_pts_dir_node = {
    .ino = 0xFFFFFFE3ULL,
    .type = VFS_TYPE_DIR,
    .mode = 0755U,
    .size = 0,
    .nlink = 2U,
    .refcount = 1U,
    .ops = &dev_pts_dir_ops
};

/* ---- /dev root directory ---- */
static int devfs_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL) { return -EINVAL; }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vfs_node_ref(dir);
        *out = dir;
        return 0;
    }
    if (strcmp(name, "tty") == 0) {
        struct vfs_node *tty = console_get_vnode();
        vfs_node_ref(tty);
        *out = tty;
        return 0;
    }
    if (strcmp(name, "null") == 0) {
        vfs_node_ref(&dev_null_node);
        *out = &dev_null_node;
        return 0;
    }
    if (strcmp(name, "zero") == 0) {
        vfs_node_ref(&dev_zero_node);
        *out = &dev_zero_node;
        return 0;
    }
    if (strcmp(name, "audio") == 0) {
        vfs_node_ref(&dev_audio_node);
        *out = &dev_audio_node;
        return 0;
    }
    if (strcmp(name, "fb0") == 0) {
        dev_fb0_node.size = framebuffer_get_size_bytes();
        vfs_node_ref(&dev_fb0_node);
        *out = &dev_fb0_node;
        return 0;
    }
    if (strcmp(name, "input") == 0) {
        vfs_node_ref(&dev_input_dir_node);
        *out = &dev_input_dir_node;
        return 0;
    }
    if (strcmp(name, "shm") == 0) {
        vfs_node_ref(&dev_shm_dir_node);
        *out = &dev_shm_dir_node;
        return 0;
    }
    if (strcmp(name, "ptmx") == 0) {
        vfs_node_ref(&dev_ptmx_node);
        *out = &dev_ptmx_node;
        return 0;
    }
    if (strcmp(name, "pts") == 0) {
        vfs_node_ref(&dev_pts_dir_node);
        *out = &dev_pts_dir_node;
        return 0;
    }
    if (strcmp(name, "urandom") == 0) {
        vfs_node_ref(&dev_urandom_node);
        *out = &dev_urandom_node;
        return 0;
    }
    if (strcmp(name, "random") == 0) {
        vfs_node_ref(&dev_random_node);
        *out = &dev_random_node;
        return 0;
    }
    return -ENOENT;
}

static int devfs_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) { return -EINVAL; }
    switch (index) {
        case 0:
            out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = 5;
            strlcpy(out->name, ".", sizeof(out->name));
            return 0;
        case 1:
            out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = 5;
            strlcpy(out->name, "..", sizeof(out->name));
            return 0;
        case 2:
            out->ino = console_get_vnode()->ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0666U; out->size = 0;
            strlcpy(out->name, "tty", sizeof(out->name));
            return 0;
        case 3:
            out->ino = dev_null_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0666U; out->size = 0;
            strlcpy(out->name, "null", sizeof(out->name));
            return 0;
        case 4:
            out->ino = dev_zero_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0666U; out->size = 0;
            strlcpy(out->name, "zero", sizeof(out->name));
            return 0;
        case 5:
            out->ino = dev_fb0_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0660U;
            out->size = framebuffer_get_size_bytes();
            strlcpy(out->name, "fb0", sizeof(out->name));
            return 0;
        case 6:
            out->ino = dev_input_dir_node.ino; out->type = VFS_TYPE_DIR; out->mode = 0755U; out->size = 2;
            strlcpy(out->name, "input", sizeof(out->name));
            return 0;
        case 7:
            out->ino = dev_shm_dir_node.ino; out->type = VFS_TYPE_DIR; out->mode = 0777U; out->size = 0;
            strlcpy(out->name, "shm", sizeof(out->name));
            return 0;
        case 8:
            out->ino = dev_audio_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0666U; out->size = 0;
            strlcpy(out->name, "audio", sizeof(out->name));
            return 0;
        case 9:
            out->ino = dev_ptmx_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0666U; out->size = 0;
            strlcpy(out->name, "ptmx", sizeof(out->name));
            return 0;
        case 10:
            out->ino = dev_pts_dir_node.ino; out->type = VFS_TYPE_DIR; out->mode = 0755U; out->size = 0;
            strlcpy(out->name, "pts", sizeof(out->name));
            return 0;
        case 11:
            out->ino = dev_urandom_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0666U; out->size = 0;
            strlcpy(out->name, "urandom", sizeof(out->name));
            return 0;
        case 12:
            out->ino = dev_random_node.ino; out->type = VFS_TYPE_CHARDEV; out->mode = 0666U; out->size = 0;
            strlcpy(out->name, "random", sizeof(out->name));
            return 0;
        default:
            return -ENOENT;
    }
}

static const struct vfs_ops devfs_dir_ops = {
    .lookup = devfs_lookup,
    .readdir = devfs_readdir
};

static struct vfs_node devfs_root_node = {
    .ino = 0xFFFFFFE0ULL,
    .type = VFS_TYPE_DIR,
    .mode = 0755U,
    .size = 5,
    .nlink = 3U,
    .refcount = 1U,
    .ops = &devfs_dir_ops
};

struct vfs_node *devfs_create_root(void)
{
    vfs_node_ref(&devfs_root_node);
    return &devfs_root_node;
}

bool devfs_is_mouse_node(const struct vfs_node *node)
{
    return node == &dev_mouse0_node;
}

bool devfs_is_audio_node(const struct vfs_node *node)
{
    return node == &dev_audio_node;
}
