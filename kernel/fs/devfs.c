#include <eagleos/devfs.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

static int64_t dev_null_read(struct vfs_node *node, uint64_t off, void *buf, size_t count)
{
    (void)node; (void)off; (void)buf; (void)count;
    return 0; /* Immediate EOF */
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
    return -ENOENT;
}

static int devfs_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) { return -EINVAL; }
    switch (index) {
        case 0:
            out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = 3;
            strlcpy(out->name, ".", sizeof(out->name));
            return 0;
        case 1:
            out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = 3;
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
    .size = 3,
    .nlink = 2U,
    .refcount = 1U,
    .ops = &devfs_dir_ops
};

struct vfs_node *devfs_create_root(void)
{
    vfs_node_ref(&devfs_root_node);
    return &devfs_root_node;
}
