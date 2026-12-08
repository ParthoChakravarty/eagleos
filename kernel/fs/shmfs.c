/*
 * EagleOS v0.11.0-11.2 Shared Memory Filesystem (/dev/shm)
 * Backed directly by PMM-allocated 4 KiB pages with O(1) physical refcounting,
 * enabling zero-copy MAP_SHARED mappings across independent processes.
 */
#include <eagleos/shmfs.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

#define SHMFS_MAX_PAGES 8192U /* 32 MiB per shared memory object (fits 1080p triple-buf) */
#define SHMFS_MAX_SIZE  ((uint64_t)SHMFS_MAX_PAGES * PMM_PAGE_SIZE)

struct shmfs_entry {
    char name[VFS_NAME_MAX + 1U];
    struct vfs_node *node;
    struct shmfs_entry *next;
};

struct shmfs_file_data {
    spinlock_t lock;
    void **pages;
    size_t page_count;
    size_t page_cap;
};

struct shmfs_dir_data {
    struct shmfs_entry *children;
};

static spinlock_t shmfs_dir_lock = SPINLOCK_INIT;
static uint64_t shmfs_next_ino = 0xE0000001ULL;

static const struct vfs_ops shmfs_dir_ops;
static const struct vfs_ops shmfs_file_ops;

static bool shmfs_grow_locked(struct vfs_node *node, struct shmfs_file_data *fd, uint64_t new_size)
{
    if (new_size > SHMFS_MAX_SIZE) { return false; }
    size_t want_pages = (size_t)((new_size + PMM_PAGE_SIZE - 1ULL) / PMM_PAGE_SIZE);

    if (want_pages > fd->page_cap) {
        size_t new_cap = (fd->page_cap == 0U) ? 16U : fd->page_cap;
        while (new_cap < want_pages) { new_cap *= 2U; }
        if (new_cap > SHMFS_MAX_PAGES) { new_cap = SHMFS_MAX_PAGES; }

        void **new_arr = (void **)kcalloc(new_cap, sizeof(void *));
        if (new_arr == NULL) { return false; }
        if (fd->pages != NULL && fd->page_count > 0U) {
            memcpy(new_arr, fd->pages, fd->page_count * sizeof(void *));
        }
        kfree(fd->pages);
        fd->pages = new_arr;
        fd->page_cap = new_cap;
    }

    while (fd->page_count < want_pages) {
        void *pg = pmm_alloc_page();
        if (pg == NULL) { return false; }
        fd->pages[fd->page_count++] = pg;
    }

    node->size = new_size;
    return true;
}

static int shmfs_file_truncate(struct vfs_node *node, uint64_t new_size)
{
    if (node == NULL || node->type != VFS_TYPE_FILE || node->ops != &shmfs_file_ops) {
        return -EINVAL;
    }
    if (new_size > SHMFS_MAX_SIZE) { return -EFBIG; }

    struct shmfs_file_data *fd = (struct shmfs_file_data *)node->fs_data;
    if (fd == NULL) { return -EIO; }

    uint64_t irq = spinlock_irq_save(&fd->lock);
    if (new_size >= node->size) {
        bool ok = shmfs_grow_locked(node, fd, new_size);
        spinlock_irq_restore(&fd->lock, irq);
        return ok ? 0 : -ENOMEM;
    }

    /* Shrink: zero tail of last retained page and release trailing pages. */
    size_t keep_pages = (size_t)((new_size + PMM_PAGE_SIZE - 1ULL) / PMM_PAGE_SIZE);
    while (fd->page_count > keep_pages) {
        fd->page_count--;
        if (fd->pages[fd->page_count] != NULL) {
            (void)pmm_free_page(fd->pages[fd->page_count]);
            fd->pages[fd->page_count] = NULL;
        }
    }
    uint64_t rem = new_size % PMM_PAGE_SIZE;
    if (rem != 0ULL && keep_pages > 0U && fd->pages[keep_pages - 1U] != NULL) {
        uint8_t *pg = (uint8_t *)fd->pages[keep_pages - 1U];
        memset(pg + rem, 0, (size_t)(PMM_PAGE_SIZE - rem));
    }
    node->size = new_size;
    spinlock_irq_restore(&fd->lock, irq);
    return 0;
}

static int64_t shmfs_file_read(struct vfs_node *node, uint64_t offset, void *buf, size_t count)
{
    if (node == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }

    struct shmfs_file_data *fd = (struct shmfs_file_data *)node->fs_data;
    if (fd == NULL) { return -EIO; }

    uint64_t irq = spinlock_irq_save(&fd->lock);
    if (offset >= node->size) {
        spinlock_irq_restore(&fd->lock, irq);
        return 0;
    }

    uint64_t avail = node->size - offset;
    size_t to_read = (count < avail) ? count : (size_t)avail;
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0U;

    while (done < to_read) {
        uint64_t pos = offset + (uint64_t)done;
        size_t pg_idx = (size_t)(pos / PMM_PAGE_SIZE);
        size_t pg_off = (size_t)(pos % PMM_PAGE_SIZE);
        size_t chunk = (size_t)PMM_PAGE_SIZE - pg_off;
        if (chunk > to_read - done) { chunk = to_read - done; }

        if (pg_idx < fd->page_count && fd->pages[pg_idx] != NULL) {
            memcpy(dst + done, (const uint8_t *)fd->pages[pg_idx] + pg_off, chunk);
        } else {
            memset(dst + done, 0, chunk);
        }
        done += chunk;
    }

    spinlock_irq_restore(&fd->lock, irq);
    return (int64_t)done;
}

static int64_t shmfs_file_write(struct vfs_node *node, uint64_t offset, const void *buf, size_t count)
{
    if (node == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }
    if (offset > SHMFS_MAX_SIZE || (uint64_t)count > SHMFS_MAX_SIZE - offset) {
        return -EFBIG;
    }

    struct shmfs_file_data *fd = (struct shmfs_file_data *)node->fs_data;
    if (fd == NULL) { return -EIO; }

    uint64_t end = offset + (uint64_t)count;
    uint64_t irq = spinlock_irq_save(&fd->lock);
    if (end > node->size && !shmfs_grow_locked(node, fd, end)) {
        spinlock_irq_restore(&fd->lock, irq);
        return -ENOMEM;
    }

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0U;
    while (done < count) {
        uint64_t pos = offset + (uint64_t)done;
        size_t pg_idx = (size_t)(pos / PMM_PAGE_SIZE);
        size_t pg_off = (size_t)(pos % PMM_PAGE_SIZE);
        size_t chunk = (size_t)PMM_PAGE_SIZE - pg_off;
        if (chunk > count - done) { chunk = count - done; }

        memcpy((uint8_t *)fd->pages[pg_idx] + pg_off, src + done, chunk);
        done += chunk;
    }

    spinlock_irq_restore(&fd->lock, irq);
    return (int64_t)done;
}

static void shmfs_file_release(struct vfs_node *node)
{
    if (node == NULL) { return; }
    struct shmfs_file_data *fd = (struct shmfs_file_data *)node->fs_data;
    if (fd != NULL) {
        for (size_t i = 0U; i < fd->page_count; i++) {
            if (fd->pages[i] != NULL) {
                (void)pmm_free_page(fd->pages[i]);
            }
        }
        kfree(fd->pages);
        kfree(fd);
    }
    kfree(node);
}

static const struct vfs_ops shmfs_file_ops = {
    .read = shmfs_file_read,
    .write = shmfs_file_write,
    .truncate = shmfs_file_truncate,
    .release = shmfs_file_release
};

static struct shmfs_entry *shmfs_find_locked(const struct shmfs_dir_data *dd, const char *name)
{
    for (struct shmfs_entry *e = dd->children; e != NULL; e = e->next) {
        if (strcmp(e->name, name) == 0) { return e; }
    }
    return NULL;
}

static int shmfs_dir_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL) { return -EINVAL; }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vfs_node_ref(dir);
        *out = dir;
        return 0;
    }

    uint64_t irq = spinlock_irq_save(&shmfs_dir_lock);
    struct shmfs_dir_data *dd = (struct shmfs_dir_data *)dir->fs_data;
    struct shmfs_entry *e = shmfs_find_locked(dd, name);
    if (e == NULL) {
        spinlock_irq_restore(&shmfs_dir_lock, irq);
        return -ENOENT;
    }
    vfs_node_ref(e->node);
    *out = e->node;
    spinlock_irq_restore(&shmfs_dir_lock, irq);
    return 0;
}

static int shmfs_dir_create(struct vfs_node *dir, const char *name, uint32_t mode, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || name[0] == '\0' || strlen(name) > VFS_NAME_MAX) {
        return -EINVAL;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) { return -EEXIST; }

    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    struct shmfs_file_data *fd = (struct shmfs_file_data *)kcalloc(1U, sizeof(struct shmfs_file_data));
    struct shmfs_entry *ent = (struct shmfs_entry *)kcalloc(1U, sizeof(struct shmfs_entry));
    if (node == NULL || fd == NULL || ent == NULL) {
        kfree(node); kfree(fd); kfree(ent);
        return -ENOMEM;
    }

    spinlock_init(&fd->lock);
    node->ino = __atomic_fetch_add(&shmfs_next_ino, 1ULL, __ATOMIC_RELAXED);
    node->type = VFS_TYPE_FILE;
    node->mode = (mode & 0777U) != 0U ? (mode & 0777U) : 0666U;
    node->size = 0ULL;
    node->nlink = 1U;
    node->refcount = 1U;
    node->ops = &shmfs_file_ops;
    node->parent = dir;
    node->fs_data = fd;

    strlcpy(ent->name, name, sizeof(ent->name));
    ent->node = node;

    uint64_t irq = spinlock_irq_save(&shmfs_dir_lock);
    struct shmfs_dir_data *dd = (struct shmfs_dir_data *)dir->fs_data;
    if (shmfs_find_locked(dd, name) != NULL) {
        spinlock_irq_restore(&shmfs_dir_lock, irq);
        kfree(ent);
        vfs_node_unref(node);
        return -EEXIST;
    }

    struct shmfs_entry **tail = &dd->children;
    while (*tail != NULL) { tail = &(*tail)->next; }
    *tail = ent;
    dir->size++;

    if (out != NULL) {
        vfs_node_ref(node);
        *out = node;
    }
    spinlock_irq_restore(&shmfs_dir_lock, irq);
    return 0;
}

static int shmfs_dir_unlink(struct vfs_node *dir, const char *name)
{
    if (dir == NULL || name == NULL) { return -EINVAL; }

    uint64_t irq = spinlock_irq_save(&shmfs_dir_lock);
    struct shmfs_dir_data *dd = (struct shmfs_dir_data *)dir->fs_data;
    struct shmfs_entry **prev = &dd->children;
    while (*prev != NULL && strcmp((*prev)->name, name) != 0) {
        prev = &(*prev)->next;
    }
    if (*prev == NULL) {
        spinlock_irq_restore(&shmfs_dir_lock, irq);
        return -ENOENT;
    }

    struct shmfs_entry *victim = *prev;
    *prev = victim->next;
    if (dir->size > 0ULL) { dir->size--; }
    struct vfs_node *vnode = victim->node;
    if (vnode->nlink > 0U) { vnode->nlink--; }
    spinlock_irq_restore(&shmfs_dir_lock, irq);

    kfree(victim);
    vfs_node_unref(vnode);
    return 0;
}

static int shmfs_dir_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL) { return -EINVAL; }
    if (index == 0U) {
        out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = dir->size;
        strlcpy(out->name, ".", sizeof(out->name));
        return 0;
    }
    if (index == 1U) {
        out->ino = dir->ino; out->type = VFS_TYPE_DIR; out->mode = dir->mode; out->size = dir->size;
        strlcpy(out->name, "..", sizeof(out->name));
        return 0;
    }

    uint64_t irq = spinlock_irq_save(&shmfs_dir_lock);
    struct shmfs_dir_data *dd = (struct shmfs_dir_data *)dir->fs_data;
    size_t cur = 2U;
    for (struct shmfs_entry *e = dd->children; e != NULL; e = e->next, cur++) {
        if (cur == index) {
            out->ino = e->node->ino;
            out->type = e->node->type;
            out->mode = e->node->mode;
            out->size = e->node->size;
            strlcpy(out->name, e->name, sizeof(out->name));
            spinlock_irq_restore(&shmfs_dir_lock, irq);
            return 0;
        }
    }
    spinlock_irq_restore(&shmfs_dir_lock, irq);
    return -ENOENT;
}

static const struct vfs_ops shmfs_dir_ops = {
    .lookup = shmfs_dir_lookup,
    .create = shmfs_dir_create,
    .unlink = shmfs_dir_unlink,
    .readdir = shmfs_dir_readdir
};

static struct shmfs_dir_data shmfs_root_data = { .children = NULL };

static struct vfs_node shmfs_root_node = {
    .ino = 0xE0000000ULL,
    .type = VFS_TYPE_DIR,
    .mode = 0777U,
    .size = 0,
    .nlink = 2U,
    .refcount = 1U,
    .ops = &shmfs_dir_ops,
    .fs_data = &shmfs_root_data
};

struct vfs_node *shmfs_create_root(void)
{
    spinlock_init(&shmfs_dir_lock);
    vfs_node_ref(&shmfs_root_node);
    return &shmfs_root_node;
}

bool shmfs_is_file_node(const struct vfs_node *node)
{
    return (node != NULL && node->type == VFS_TYPE_FILE && node->ops == &shmfs_file_ops);
}

bool shmfs_get_page_phys(struct vfs_node *node, size_t page_index, uint64_t *phys_out)
{
    if (!shmfs_is_file_node(node) || phys_out == NULL) { return false; }
    struct shmfs_file_data *fd = (struct shmfs_file_data *)node->fs_data;
    if (fd == NULL) { return false; }

    uint64_t irq = spinlock_irq_save(&fd->lock);
    if (page_index >= fd->page_count || fd->pages[page_index] == NULL) {
        spinlock_irq_restore(&fd->lock, irq);
        return false;
    }
    uint64_t phys = pmm_virt_to_phys(fd->pages[page_index]);
    if (phys == 0ULL || !pmm_ref_phys(phys)) {
        spinlock_irq_restore(&fd->lock, irq);
        return false;
    }
    *phys_out = phys;
    spinlock_irq_restore(&fd->lock, irq);
    return true;
}
