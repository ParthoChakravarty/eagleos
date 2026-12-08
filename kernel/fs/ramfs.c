#include <eagleos/ramfs.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

#define RAMFS_MAX_FILE_SIZE (4ULL * 1024ULL * 1024ULL)

struct ramfs_entry {
    char name[VFS_NAME_MAX + 1U];
    struct vfs_node *node;
    struct ramfs_entry *next;
};

struct ramfs_data {
    uint8_t *buffer;
    size_t capacity;
    struct ramfs_entry *children;
};

static spinlock_t ramfs_lock = SPINLOCK_INIT;
static uint64_t next_ino = 1;

static const struct vfs_ops ramfs_ops;

static struct vfs_node *ramfs_alloc_node(
    enum vfs_node_type type,
    uint32_t mode,
    struct vfs_node *parent
)
{
    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    if (node == NULL) {
        return NULL;
    }

    struct ramfs_data *data = (struct ramfs_data *)kcalloc(1U, sizeof(struct ramfs_data));
    if (data == NULL) {
        kfree(node);
        return NULL;
    }

    node->ino = __atomic_fetch_add(&next_ino, 1U, __ATOMIC_RELAXED);
    node->type = type;
    node->mode = mode & 07777U;
    node->size = 0;
    node->nlink = (type == VFS_TYPE_DIR) ? 2U : 1U;
    node->refcount = 1U;
    node->ops = &ramfs_ops;
    node->parent = (parent != NULL) ? parent : node;
    node->fs_data = data;
    return node;
}

static void ramfs_release(struct vfs_node *node)
{
    if (node == NULL) {
        return;
    }

    struct ramfs_data *data = (struct ramfs_data *)node->fs_data;
    if (data != NULL) {
        if (data->buffer != NULL) {
            kfree(data->buffer);
        }
        struct ramfs_entry *child = data->children;
        while (child != NULL) {
            struct ramfs_entry *next = child->next;
            vfs_node_unref(child->node);
            kfree(child);
            child = next;
        }
        kfree(data);
    }

    kfree(node);
}

static struct ramfs_entry *find_entry_locked(const struct ramfs_data *dir_data, const char *name)
{
    for (struct ramfs_entry *e = dir_data->children; e != NULL; e = e->next) {
        if (strcmp(e->name, name) == 0) {
            return e;
        }
    }
    return NULL;
}

static int ramfs_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL) {
        return -EINVAL;
    }
    if (dir->type != VFS_TYPE_DIR) {
        return -ENOTDIR;
    }

    if (strcmp(name, ".") == 0) {
        vfs_node_ref(dir);
        *out = dir;
        return 0;
    }
    if (strcmp(name, "..") == 0) {
        struct vfs_node *parent = (dir->parent != NULL) ? dir->parent : dir;
        vfs_node_ref(parent);
        *out = parent;
        return 0;
    }

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *dir_data = (struct ramfs_data *)dir->fs_data;
    struct ramfs_entry *entry = find_entry_locked(dir_data, name);
    if (entry == NULL) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return -ENOENT;
    }

    vfs_node_ref(entry->node);
    *out = entry->node;
    spinlock_irq_restore(&ramfs_lock, irq);
    return 0;
}

static int ramfs_add_child(
    struct vfs_node *dir,
    const char *name,
    enum vfs_node_type type,
    uint32_t mode,
    struct vfs_node **out
)
{
    if (dir == NULL || name == NULL || name[0] == '\0' || strlen(name) > VFS_NAME_MAX) {
        return -EINVAL;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return -EEXIST;
    }
    if (dir->type != VFS_TYPE_DIR) {
        return -ENOTDIR;
    }

    struct vfs_node *child_node = ramfs_alloc_node(type, mode, dir);
    if (child_node == NULL) {
        return -ENOMEM;
    }

    struct ramfs_entry *entry = (struct ramfs_entry *)kcalloc(1U, sizeof(struct ramfs_entry));
    if (entry == NULL) {
        vfs_node_unref(child_node);
        return -ENOMEM;
    }

    strlcpy(entry->name, name, sizeof(entry->name));
    entry->node = child_node; /* directory owns initial ref */

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *dir_data = (struct ramfs_data *)dir->fs_data;
    if (find_entry_locked(dir_data, name) != NULL) {
        spinlock_irq_restore(&ramfs_lock, irq);
        kfree(entry);
        vfs_node_unref(child_node);
        return -EEXIST;
    }

    /* Append at end so readdir preserves creation order. */
    struct ramfs_entry **tail = &dir_data->children;
    while (*tail != NULL) {
        tail = &(*tail)->next;
    }
    *tail = entry;

    if (type == VFS_TYPE_DIR) {
        dir->nlink++;
    }
    dir->size++;

    if (out != NULL) {
        vfs_node_ref(child_node);
        *out = child_node;
    }

    spinlock_irq_restore(&ramfs_lock, irq);
    return 0;
}

static int ramfs_create(
    struct vfs_node *dir,
    const char *name,
    uint32_t mode,
    struct vfs_node **out
)
{
    return ramfs_add_child(dir, name, VFS_TYPE_FILE, mode, out);
}

static int ramfs_mkdir(
    struct vfs_node *dir,
    const char *name,
    uint32_t mode,
    struct vfs_node **out
)
{
    return ramfs_add_child(dir, name, VFS_TYPE_DIR, mode, out);
}

static int ramfs_link(struct vfs_node *dir, const char *name, struct vfs_node *target)
{
    if (dir == NULL || name == NULL || name[0] == '\0' || strlen(name) > VFS_NAME_MAX ||
        target == NULL || dir->type != VFS_TYPE_DIR || target->type == VFS_TYPE_DIR) {
        return -EINVAL;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return -EEXIST;
    }

    struct ramfs_entry *entry = (struct ramfs_entry *)kcalloc(1U, sizeof(struct ramfs_entry));
    if (entry == NULL) { return -ENOMEM; }

    strlcpy(entry->name, name, sizeof(entry->name));
    entry->node = target;

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *dir_data = (struct ramfs_data *)dir->fs_data;
    if (find_entry_locked(dir_data, name) != NULL) {
        spinlock_irq_restore(&ramfs_lock, irq);
        kfree(entry);
        return -EEXIST;
    }

    vfs_node_ref(target);
    target->nlink++;
    dir->size++;

    struct ramfs_entry **tail = &dir_data->children;
    while (*tail != NULL) { tail = &(*tail)->next; }
    *tail = entry;

    spinlock_irq_restore(&ramfs_lock, irq);
    return 0;
}

static int ramfs_unlink(struct vfs_node *dir, const char *name)
{
    if (dir == NULL || name == NULL) {
        return -EINVAL;
    }
    if (dir->type != VFS_TYPE_DIR) {
        return -ENOTDIR;
    }

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *dir_data = (struct ramfs_data *)dir->fs_data;

    struct ramfs_entry **prev = &dir_data->children;
    while (*prev != NULL && strcmp((*prev)->name, name) != 0) {
        prev = &(*prev)->next;
    }

    if (*prev == NULL) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return -ENOENT;
    }

    struct ramfs_entry *victim = *prev;
    if (victim->node->type == VFS_TYPE_DIR) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return -EISDIR;
    }

    *prev = victim->next;
    if (victim->node->nlink > 0) {
        victim->node->nlink--;
    }
    if (dir->size > 0) {
        dir->size--;
    }

    struct vfs_node *node_to_drop = victim->node;
    spinlock_irq_restore(&ramfs_lock, irq);

    kfree(victim);
    vfs_node_unref(node_to_drop);
    return 0;
}

static int ramfs_rmdir(struct vfs_node *dir, const char *name)
{
    if (dir == NULL || name == NULL) {
        return -EINVAL;
    }
    if (dir->type != VFS_TYPE_DIR) {
        return -ENOTDIR;
    }

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *dir_data = (struct ramfs_data *)dir->fs_data;

    struct ramfs_entry **prev = &dir_data->children;
    while (*prev != NULL && strcmp((*prev)->name, name) != 0) {
        prev = &(*prev)->next;
    }

    if (*prev == NULL) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return -ENOENT;
    }

    struct ramfs_entry *victim = *prev;
    if (victim->node->type != VFS_TYPE_DIR) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return -ENOTDIR;
    }

    struct ramfs_data *victim_data = (struct ramfs_data *)victim->node->fs_data;
    if (victim_data->children != NULL) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return -ENOTEMPTY;
    }

    *prev = victim->next;
    if (dir->nlink > 2U) {
        dir->nlink--;
    }
    if (dir->size > 0) {
        dir->size--;
    }
    victim->node->nlink = 0;

    struct vfs_node *node_to_drop = victim->node;
    spinlock_irq_restore(&ramfs_lock, irq);

    kfree(victim);
    vfs_node_unref(node_to_drop);
    return 0;
}

static int64_t ramfs_read(struct vfs_node *node, uint64_t offset, void *buf, size_t count)
{
    if (node == NULL || node->type != VFS_TYPE_FILE) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *data = (struct ramfs_data *)node->fs_data;

    if (offset >= node->size) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return 0;
    }

    uint64_t remaining = node->size - offset;
    size_t to_read = (remaining < (uint64_t)count) ? (size_t)remaining : count;
    if (to_read > 0 && data->buffer != NULL) {
        memcpy(buf, data->buffer + offset, to_read);
    }

    spinlock_irq_restore(&ramfs_lock, irq);
    return (int64_t)to_read;
}

static int64_t ramfs_write(struct vfs_node *node, uint64_t offset, const void *buf, size_t count)
{
    if (node == NULL || node->type != VFS_TYPE_FILE) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    if (offset > RAMFS_MAX_FILE_SIZE || count > RAMFS_MAX_FILE_SIZE - offset) {
        return -EFBIG;
    }

    size_t end_pos = (size_t)(offset + (uint64_t)count);

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *data = (struct ramfs_data *)node->fs_data;

    if (end_pos > data->capacity) {
        size_t new_cap = (data->capacity == 0) ? 256U : data->capacity;
        while (new_cap < end_pos) {
            new_cap *= 2U;
        }
        if (new_cap > (size_t)RAMFS_MAX_FILE_SIZE) {
            new_cap = (size_t)RAMFS_MAX_FILE_SIZE;
        }

        uint8_t *old_buf = data->buffer;
        size_t old_size = (size_t)node->size;
        spinlock_irq_restore(&ramfs_lock, irq);

        uint8_t *fresh = (uint8_t *)kmalloc(new_cap);
        if (fresh == NULL) {
            return -ENOMEM;
        }

        irq = spinlock_irq_save(&ramfs_lock);
        if (data->capacity >= end_pos) {
            /* Another writer already grew the buffer. */
            spinlock_irq_restore(&ramfs_lock, irq);
            kfree(fresh);
            irq = spinlock_irq_save(&ramfs_lock);
        } else {
            old_buf = data->buffer;
            old_size = (size_t)node->size;
            if (old_buf != NULL && old_size > 0) {
                memcpy(fresh, old_buf, old_size);
            }
            if (new_cap > old_size) {
                memset(fresh + old_size, 0, new_cap - old_size);
            }
            data->buffer = fresh;
            data->capacity = new_cap;
            spinlock_irq_restore(&ramfs_lock, irq);
            if (old_buf != NULL) {
                kfree(old_buf);
            }
            irq = spinlock_irq_save(&ramfs_lock);
        }
    }

    if (offset > node->size) {
        memset(data->buffer + node->size, 0, (size_t)(offset - node->size));
    }

    memcpy(data->buffer + offset, buf, count);
    if ((uint64_t)end_pos > node->size) {
        node->size = (uint64_t)end_pos;
    }

    spinlock_irq_restore(&ramfs_lock, irq);
    return (int64_t)count;
}

static int ramfs_truncate(struct vfs_node *node, uint64_t new_size)
{
    if (node == NULL || node->type != VFS_TYPE_FILE) {
        return -EINVAL;
    }
    if (new_size > RAMFS_MAX_FILE_SIZE) {
        return -EFBIG;
    }

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *data = (struct ramfs_data *)node->fs_data;

    if (new_size == 0) {
        uint8_t *old_buf = data->buffer;
        data->buffer = NULL;
        data->capacity = 0;
        node->size = 0;
        spinlock_irq_restore(&ramfs_lock, irq);
        if (old_buf != NULL) {
            kfree(old_buf);
        }
        return 0;
    }

    if (new_size < node->size) {
        if (data->buffer != NULL) {
            memset(data->buffer + new_size, 0, (size_t)(node->size - new_size));
        }
        node->size = new_size;
        spinlock_irq_restore(&ramfs_lock, irq);
        return 0;
    }

    if (new_size > node->size) {
        size_t target_size = (size_t)new_size;
        if (target_size > data->capacity) {
            size_t new_cap = (data->capacity == 0) ? 256U : data->capacity;
            while (new_cap < target_size) {
                new_cap *= 2U;
            }
            if (new_cap > (size_t)RAMFS_MAX_FILE_SIZE) {
                new_cap = (size_t)RAMFS_MAX_FILE_SIZE;
            }

            spinlock_irq_restore(&ramfs_lock, irq);
            uint8_t *fresh = (uint8_t *)kmalloc(new_cap);
            if (fresh == NULL) {
                return -ENOMEM;
            }

            irq = spinlock_irq_save(&ramfs_lock);
            if (data->capacity >= target_size) {
                spinlock_irq_restore(&ramfs_lock, irq);
                kfree(fresh);
                irq = spinlock_irq_save(&ramfs_lock);
            } else {
                uint8_t *old_buf = data->buffer;
                size_t old_size = (size_t)node->size;
                if (old_buf != NULL && old_size > 0) {
                    memcpy(fresh, old_buf, old_size);
                }
                if (new_cap > old_size) {
                    memset(fresh + old_size, 0, new_cap - old_size);
                }
                data->buffer = fresh;
                data->capacity = new_cap;
                spinlock_irq_restore(&ramfs_lock, irq);
                if (old_buf != NULL) {
                    kfree(old_buf);
                }
                irq = spinlock_irq_save(&ramfs_lock);
            }
        }
        if (new_size > node->size && data->buffer != NULL) {
            memset(data->buffer + node->size, 0, (size_t)(new_size - node->size));
            node->size = new_size;
        }
    }

    spinlock_irq_restore(&ramfs_lock, irq);
    return 0;
}

static int ramfs_rename(
    struct vfs_node *old_dir,
    const char *old_name,
    struct vfs_node *new_dir,
    const char *new_name
)
{
    if (old_dir == NULL || old_name == NULL || new_dir == NULL || new_name == NULL ||
        old_name[0] == '\0' || new_name[0] == '\0' || strlen(new_name) > VFS_NAME_MAX ||
        old_dir->type != VFS_TYPE_DIR || new_dir->type != VFS_TYPE_DIR) {
        return -EINVAL;
    }
    if (strcmp(old_name, ".") == 0 || strcmp(old_name, "..") == 0 ||
        strcmp(new_name, ".") == 0 || strcmp(new_name, "..") == 0) {
        return -EINVAL;
    }

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *old_data = (struct ramfs_data *)old_dir->fs_data;
    struct ramfs_data *new_data = (struct ramfs_data *)new_dir->fs_data;

    struct ramfs_entry **old_prev = &old_data->children;
    while (*old_prev != NULL && strcmp((*old_prev)->name, old_name) != 0) {
        old_prev = &(*old_prev)->next;
    }
    if (*old_prev == NULL) {
        spinlock_irq_restore(&ramfs_lock, irq);
        return -ENOENT;
    }
    struct ramfs_entry *src_entry = *old_prev;
    struct vfs_node *src_node = src_entry->node;

    struct ramfs_entry **new_prev = &new_data->children;
    while (*new_prev != NULL && strcmp((*new_prev)->name, new_name) != 0) {
        new_prev = &(*new_prev)->next;
    }
    struct ramfs_entry *dst_entry = *new_prev;

    if (dst_entry != NULL) {
        if (dst_entry->node == src_node) {
            spinlock_irq_restore(&ramfs_lock, irq);
            return 0;
        }
        if (src_node->type == VFS_TYPE_DIR && dst_entry->node->type != VFS_TYPE_DIR) {
            spinlock_irq_restore(&ramfs_lock, irq);
            return -ENOTDIR;
        }
        if (src_node->type != VFS_TYPE_DIR && dst_entry->node->type == VFS_TYPE_DIR) {
            spinlock_irq_restore(&ramfs_lock, irq);
            return -EISDIR;
        }
        if (dst_entry->node->type == VFS_TYPE_DIR) {
            struct ramfs_data *dst_dir_data = (struct ramfs_data *)dst_entry->node->fs_data;
            if (dst_dir_data->children != NULL) {
                spinlock_irq_restore(&ramfs_lock, irq);
                return -ENOTEMPTY;
            }
        }
    }

    *old_prev = src_entry->next;
    src_entry->next = NULL;
    if (old_dir->size > 0) { old_dir->size--; }
    if (src_node->type == VFS_TYPE_DIR && old_dir->nlink > 2U) {
        old_dir->nlink--;
    }

    struct vfs_node *victim_node = NULL;
    struct ramfs_entry *victim_entry = NULL;
    if (dst_entry != NULL) {
        new_prev = &new_data->children;
        while (*new_prev != NULL && *new_prev != dst_entry) {
            new_prev = &(*new_prev)->next;
        }
        if (*new_prev == dst_entry) {
            *new_prev = dst_entry->next;
            if (new_dir->size > 0) { new_dir->size--; }
            if (dst_entry->node->type == VFS_TYPE_DIR) {
                if (new_dir->nlink > 2U) { new_dir->nlink--; }
                dst_entry->node->nlink = 0U;
            } else if (dst_entry->node->nlink > 0U) {
                dst_entry->node->nlink--;
            }
            victim_node = dst_entry->node;
            victim_entry = dst_entry;
        }
    }

    strlcpy(src_entry->name, new_name, sizeof(src_entry->name));
    struct ramfs_entry **tail = &new_data->children;
    while (*tail != NULL) { tail = &(*tail)->next; }
    *tail = src_entry;
    new_dir->size++;
    if (src_node->type == VFS_TYPE_DIR) {
        new_dir->nlink++;
        src_node->parent = new_dir;
    }

    spinlock_irq_restore(&ramfs_lock, irq);

    if (victim_entry != NULL) { kfree(victim_entry); }
    if (victim_node != NULL) { vfs_node_unref(victim_node); }
    return 0;
}

static int ramfs_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) {
        return -EINVAL;
    }
    if (dir->type != VFS_TYPE_DIR) {
        return -ENOTDIR;
    }

    if (index == 0) {
        out->ino = dir->ino;
        out->type = VFS_TYPE_DIR;
        out->mode = dir->mode;
        out->size = dir->size;
        strlcpy(out->name, ".", sizeof(out->name));
        return 0;
    }
    if (index == 1U) {
        struct vfs_node *parent = (dir->parent != NULL) ? dir->parent : dir;
        out->ino = parent->ino;
        out->type = VFS_TYPE_DIR;
        out->mode = parent->mode;
        out->size = parent->size;
        strlcpy(out->name, "..", sizeof(out->name));
        return 0;
    }

    uint64_t irq = spinlock_irq_save(&ramfs_lock);
    struct ramfs_data *dir_data = (struct ramfs_data *)dir->fs_data;

    size_t cur_index = 2U;
    for (struct ramfs_entry *e = dir_data->children; e != NULL; e = e->next) {
        if (cur_index == index) {
            out->ino = e->node->ino;
            out->type = e->node->type;
            out->mode = e->node->mode;
            out->size = e->node->size;
            strlcpy(out->name, e->name, sizeof(out->name));
            spinlock_irq_restore(&ramfs_lock, irq);
            return 0;
        }
        cur_index++;
    }

    spinlock_irq_restore(&ramfs_lock, irq);
    return -ENOENT;
}

static const struct vfs_ops ramfs_ops = {
    .read = ramfs_read,
    .write = ramfs_write,
    .truncate = ramfs_truncate,
    .lookup = ramfs_lookup,
    .create = ramfs_create,
    .mkdir = ramfs_mkdir,
    .link = ramfs_link,
    .unlink = ramfs_unlink,
    .rmdir = ramfs_rmdir,
    .rename = ramfs_rename,
    .readdir = ramfs_readdir,
    .release = ramfs_release
};

struct vfs_node *ramfs_create_root(void)
{
    spinlock_init(&ramfs_lock);
    next_ino = 1;
    return ramfs_alloc_node(VFS_TYPE_DIR, 0755U, NULL);
}
