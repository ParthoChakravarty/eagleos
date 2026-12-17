#include <eagleos/vfs.h>
#include <eagleos/unix_sock.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

struct vfs_mount {
    bool active;
    char path[VFS_PATH_MAX];
    char fs_type[16];
    char device[32];
    struct vfs_node *root;
    struct vfs_node *mountpoint;
    struct vfs_node *parent;
    int parent_mount;
};

static struct vfs_mount mounts[VFS_MAX_MOUNTS];
static spinlock_t mount_lock = SPINLOCK_INIT;
static struct vfs_node *root_vnode;
static struct vfs_fd_table kernel_fds;
static bool vfs_ready;

static void vfs_file_ref(struct vfs_file *file)
{
    __atomic_add_fetch(&file->refcount, 1U, __ATOMIC_RELAXED);
}

static void vfs_file_unref(struct vfs_file *file)
{
    if (file == NULL) { return; }
    if (__atomic_sub_fetch(&file->refcount, 1U, __ATOMIC_ACQ_REL) == 0U) {
        vfs_node_unref(file->node);
        kfree(file);
    }
}

void vfs_node_ref(struct vfs_node *node)
{
    if (node != NULL) {
        __atomic_add_fetch(&node->refcount, 1U, __ATOMIC_RELAXED);
    }
}

void vfs_node_unref(struct vfs_node *node)
{
    if (node == NULL) { return; }
    if (__atomic_sub_fetch(&node->refcount, 1U, __ATOMIC_ACQ_REL) == 0U) {
        if (node->ops != NULL && node->ops->release != NULL) {
            node->ops->release(node);
        }
    }
}

bool vfs_init(struct vfs_node *root_node)
{
    vfs_ready = false;
    root_vnode = NULL;
    spinlock_init(&mount_lock);
    memset(mounts, 0, sizeof(mounts));

    if (root_node == NULL || root_node->type != VFS_TYPE_DIR) {
        return false;
    }

    root_vnode = root_node;
    vfs_node_ref(root_vnode);
    vfs_fd_table_init(&kernel_fds);

    mounts[0].active = true;
    strlcpy(mounts[0].path, "/", sizeof(mounts[0].path));
    strlcpy(mounts[0].fs_type, "ramfs", sizeof(mounts[0].fs_type));
    strlcpy(mounts[0].device, "none", sizeof(mounts[0].device));
    mounts[0].root = root_vnode;
    mounts[0].mountpoint = NULL;
    mounts[0].parent = NULL;
    mounts[0].parent_mount = -1;
    vfs_node_ref(root_vnode);

    vfs_ready = true;
    return true;
}

bool vfs_is_initialized(void) { return vfs_ready; }
struct vfs_node *vfs_root(void) { return root_vnode; }
struct vfs_fd_table *vfs_kernel_fd_table(void) { return vfs_ready ? &kernel_fds : NULL; }

static int resolve_node_ex(const char *normalized, struct vfs_node **out_node, int *mount_id_out);
static int resolve_parent_ex(const char *normalized, struct vfs_node **parent_out,
                             char *leaf_out, size_t leaf_cap, int *mount_id_out);

int vfs_mount(const char *path, struct vfs_node *fs_root, const char *fs_type, const char *device)
{
    if (!vfs_ready || path == NULL || fs_root == NULL || fs_root->type != VFS_TYPE_DIR) {
        return -EINVAL;
    }

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path("/", path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    /* Ensure mountpoint directory exists on underlying tree (if not "/"). */
    struct vfs_node *mp_node = NULL;
    struct vfs_node *mp_parent = NULL;
    int mp_parent_mount = -1;
    if (!(normalized[0] == '/' && normalized[1] == '\0')) {
        struct vfs_stat st;
        if (vfs_stat("/", normalized, &st) < 0) {
            (void)vfs_mkdir("/", normalized, 0755U);
        }
        (void)resolve_node_ex(normalized, &mp_node, NULL);
        char leaf[VFS_NAME_MAX + 1U];
        (void)resolve_parent_ex(normalized, &mp_parent, leaf, sizeof(leaf), &mp_parent_mount);
    }

    uint64_t irq = spinlock_irq_save(&mount_lock);
    int slot = -1;
    for (size_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].active && strcmp(mounts[i].path, normalized) == 0) {
            spinlock_irq_restore(&mount_lock, irq);
            if (mp_node != NULL) { vfs_node_unref(mp_node); }
            if (mp_parent != NULL) { vfs_node_unref(mp_parent); }
            return -EBUSY;
        }
        if (!mounts[i].active && slot < 0) {
            slot = (int)i;
        }
    }

    if (slot < 0) {
        spinlock_irq_restore(&mount_lock, irq);
        if (mp_node != NULL) { vfs_node_unref(mp_node); }
        if (mp_parent != NULL) { vfs_node_unref(mp_parent); }
        return -ENOSPC;
    }

    mounts[slot].active = true;
    strlcpy(mounts[slot].path, normalized, sizeof(mounts[slot].path));
    strlcpy(mounts[slot].fs_type, (fs_type != NULL) ? fs_type : "unknown", sizeof(mounts[slot].fs_type));
    strlcpy(mounts[slot].device, (device != NULL) ? device : "none", sizeof(mounts[slot].device));
    mounts[slot].root = fs_root;
    mounts[slot].mountpoint = mp_node;
    mounts[slot].parent = mp_parent;
    mounts[slot].parent_mount = mp_parent_mount;
    vfs_node_ref(fs_root);

    spinlock_irq_restore(&mount_lock, irq);
    return 0;
}


bool vfs_is_mounted(const char *path)
{
    if (!vfs_ready || path == NULL) { return false; }
    char normalized[VFS_PATH_MAX];
    if (vfs_normalize_path("/", path, normalized, sizeof(normalized)) < 0) {
        return false;
    }
    uint64_t irq = spinlock_irq_save(&mount_lock);
    bool found = false;
    for (size_t i = 0U; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].active && strcmp(mounts[i].path, normalized) == 0) {
            found = true;
            break;
        }
    }
    spinlock_irq_restore(&mount_lock, irq);
    return found;
}

int vfs_umount(const char *path, bool force)
{
    if (!vfs_ready || path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path("/", path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    if (strcmp(normalized, "/") == 0 ||
        strcmp(normalized, "/dev") == 0 ||
        strcmp(normalized, "/dev/shm") == 0 ||
        strcmp(normalized, "/proc") == 0) {
        return -EBUSY;
    }

    uint64_t irq = spinlock_irq_save(&mount_lock);
    int slot = -1;
    for (size_t i = 1U; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].active && strcmp(mounts[i].path, normalized) == 0) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        spinlock_irq_restore(&mount_lock, irq);
        return -ENOENT;
    }

    for (size_t i = 1U; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].active && mounts[i].parent_mount == slot) {
            spinlock_irq_restore(&mount_lock, irq);
            return -EBUSY;
        }
    }

    if (!force && mounts[slot].root != NULL &&
        __atomic_load_n(&mounts[slot].root->refcount, __ATOMIC_ACQUIRE) > 1U) {
        spinlock_irq_restore(&mount_lock, irq);
        return -EBUSY;
    }

    struct vfs_node *old_root = mounts[slot].root;
    struct vfs_node *old_mp   = mounts[slot].mountpoint;
    struct vfs_node *old_par  = mounts[slot].parent;

    memset(&mounts[slot], 0, sizeof(mounts[slot]));
    mounts[slot].parent_mount = -1;
    spinlock_irq_restore(&mount_lock, irq);

    if (old_root != NULL) { vfs_node_unref(old_root); }
    if (old_mp != NULL)   { vfs_node_unref(old_mp); }
    if (old_par != NULL)  { vfs_node_unref(old_par); }
    return 0;
}

int vfs_umount_by_device_prefix(const char *dev_prefix)
{
    if (!vfs_ready || dev_prefix == NULL || dev_prefix[0] == '\0') {
        return 0;
    }
    size_t plen = strlen(dev_prefix);
    int unmounted = 0;

    for (;;) {
        char target[VFS_PATH_MAX];
        target[0] = '\0';

        uint64_t irq = spinlock_irq_save(&mount_lock);
        for (size_t i = 1U; i < VFS_MAX_MOUNTS; i++) {
            if (!mounts[i].active) { continue; }
            if (strncmp(mounts[i].device, dev_prefix, plen) == 0) {
                char next_c = mounts[i].device[plen];
                if (next_c == '\0' || next_c == 'p' || (next_c >= '0' && next_c <= '9')) {
                    strlcpy(target, mounts[i].path, sizeof(target));
                    break;
                }
            }
        }
        spinlock_irq_restore(&mount_lock, irq);

        if (target[0] == '\0') { break; }
        if (vfs_umount(target, true) == 0) {
            unmounted++;
        } else {
            break;
        }
    }
    return unmounted;
}

size_t vfs_mount_count(void)
{
    if (!vfs_ready) { return 0; }
    uint64_t irq = spinlock_irq_save(&mount_lock);
    size_t count = 0;
    for (size_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].active) { count++; }
    }
    spinlock_irq_restore(&mount_lock, irq);
    return count;
}

bool vfs_get_mount_info(size_t index, struct vfs_mount_info *out)
{
    if (!vfs_ready || out == NULL) { return false; }
    uint64_t irq = spinlock_irq_save(&mount_lock);
    size_t seen = 0;
    for (size_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!mounts[i].active) { continue; }
        if (seen == index) {
            strlcpy(out->path, mounts[i].path, sizeof(out->path));
            strlcpy(out->fs_type, mounts[i].fs_type, sizeof(out->fs_type));
            strlcpy(out->device, mounts[i].device, sizeof(out->device));
            spinlock_irq_restore(&mount_lock, irq);
            return true;
        }
        seen++;
    }
    spinlock_irq_restore(&mount_lock, irq);
    return false;
}

void vfs_fd_table_init(struct vfs_fd_table *table)
{
    if (table == NULL) { return; }
    memset(table->entries, 0, sizeof(table->entries));
    memset(table->fd_flags, 0, sizeof(table->fd_flags));
    table->refcount = 1U;
    spinlock_init(&table->lock);
}

void vfs_fd_table_destroy(struct vfs_fd_table *table)
{
    if (table == NULL) { return; }
    for (size_t i = 0; i < VFS_MAX_FDS; i++) {
        (void)vfs_close(table, (int)i);
    }
}

bool vfs_fd_table_attach_stdio(struct vfs_fd_table *table, struct vfs_node *console_node)
{
    if (table == NULL || console_node == NULL) { return false; }
    const uint32_t stdio_flags[3] = { VFS_O_RDONLY, VFS_O_WRONLY, VFS_O_WRONLY };
    for (int fd = 0; fd < 3; fd++) {
        struct vfs_file *file = (struct vfs_file *)kcalloc(1U, sizeof(struct vfs_file));
        if (file == NULL) {
            vfs_fd_table_destroy(table);
            return false;
        }
        vfs_node_ref(console_node);
        file->node = console_node;
        file->offset = 0;
        file->flags = stdio_flags[fd];
        file->refcount = 1U;
        file->mount_id = -1;
        spinlock_init(&file->lock);
        table->entries[fd] = file;
    }
    return true;
}

bool vfs_fd_table_clone(struct vfs_fd_table *dst, struct vfs_fd_table *src)
{
    if (dst == NULL || src == NULL) { return false; }
    vfs_fd_table_init(dst);

    uint64_t irq = spinlock_irq_save(&src->lock);
    for (size_t i = 0; i < VFS_MAX_FDS; i++) {
        struct vfs_file *f = src->entries[i];
        if (f != NULL) {
            vfs_file_ref(f);
            dst->entries[i] = f;
            dst->fd_flags[i] = src->fd_flags[i];
        }
    }
    spinlock_irq_restore(&src->lock, irq);
    return true;
}

int vfs_install_vnode_fd(struct vfs_fd_table *table, struct vfs_node *node, uint32_t flags)
{
    if (!vfs_ready || table == NULL || node == NULL) { return -EINVAL; }

    struct vfs_file *file = (struct vfs_file *)kcalloc(1U, sizeof(struct vfs_file));
    if (file == NULL) { return -ENOMEM; }

    vfs_node_ref(node);
    file->node = node;
    file->offset = 0;
    file->flags = flags;
    file->refcount = 1U;
    file->mount_id = -1;
    spinlock_init(&file->lock);

    uint64_t irq = spinlock_irq_save(&table->lock);
    int fd = -EMFILE;
    for (size_t i = 0; i < VFS_MAX_FDS; i++) {
        if (table->entries[i] == NULL) {
            table->entries[i] = file;
            table->fd_flags[i] = ((flags & VFS_O_CLOEXEC) != 0U) ? VFS_FD_CLOEXEC : 0U;
            fd = (int)i;
            break;
        }
    }
    spinlock_irq_restore(&table->lock, irq);

    if (fd < 0) { vfs_file_unref(file); }
    return fd;
}

int vfs_normalize_path(const char *cwd, const char *path, char *out, size_t out_cap)
{
    if (path == NULL || path[0] == '\0' || out == NULL || out_cap < 2U) {
        return -EINVAL;
    }

    char combined[VFS_PATH_MAX];
    if (path[0] == '/') {
        if (strlen(path) >= sizeof(combined)) { return -ENAMETOOLONG; }
        strlcpy(combined, path, sizeof(combined));
    } else {
        const char *base = (cwd != NULL && cwd[0] == '/') ? cwd : "/";
        size_t base_len = strlen(base);
        size_t path_len = strlen(path);
        bool need_slash = (base_len == 0 || base[base_len - 1U] != '/');

        if (base_len + (need_slash ? 1U : 0U) + path_len >= sizeof(combined)) {
            return -ENAMETOOLONG;
        }

        memcpy(combined, base, base_len);
        size_t combined_len = base_len;
        if (need_slash) { combined[combined_len++] = '/'; }
        memcpy(combined + combined_len, path, path_len + 1U);
    }

    char segments[32][VFS_NAME_MAX + 1U];
    size_t depth = 0;

    const char *p = combined;
    while (*p != '\0') {
        while (*p == '/') { p++; }
        if (*p == '\0') { break; }

        const char *start = p;
        while (*p != '\0' && *p != '/') { p++; }
        size_t seg_len = (size_t)(p - start);

        if (seg_len > VFS_NAME_MAX) { return -ENAMETOOLONG; }
        if (seg_len == 1U && start[0] == '.') { continue; }
        if (seg_len == 2U && start[0] == '.' && start[1] == '.') {
            if (depth > 0) { depth--; }
            continue;
        }
        if (depth >= 32U) { return -ENAMETOOLONG; }

        memcpy(segments[depth], start, seg_len);
        segments[depth][seg_len] = '\0';
        depth++;
    }

    if (depth == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }

    size_t pos = 0;
    for (size_t i = 0; i < depth; i++) {
        size_t seg_len = strlen(segments[i]);
        if (pos + 1U + seg_len >= out_cap) { return -ENAMETOOLONG; }
        out[pos++] = '/';
        memcpy(out + pos, segments[i], seg_len);
        pos += seg_len;
    }
    out[pos] = '\0';
    return 0;
}

static struct vfs_node *find_mount_for_path(
    const char *normalized,
    const char **rel_out,
    int *mount_id_out
)
{
    uint64_t irq = spinlock_irq_save(&mount_lock);

    int best_idx = 0;
    size_t best_len = 0;

    for (size_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!mounts[i].active) { continue; }
        const char *mp = mounts[i].path;
        size_t mlen = strlen(mp);

        if (mlen == 1U && mp[0] == '/') {
            if (best_len == 0) {
                best_idx = (int)i;
                best_len = 1U;
            }
            continue;
        }

        if (strncmp(normalized, mp, mlen) == 0 &&
            (normalized[mlen] == '\0' || normalized[mlen] == '/')) {
            if (mlen > best_len) {
                best_idx = (int)i;
                best_len = mlen;
            }
        }
    }

    struct vfs_node *start = mounts[best_idx].root;
    vfs_node_ref(start);
    if (mount_id_out != NULL) { *mount_id_out = best_idx; }

    const char *rel = normalized + best_len;
    while (*rel == '/') { rel++; }
    if (rel_out != NULL) { *rel_out = rel; }

    spinlock_irq_restore(&mount_lock, irq);
    return start;
}

static int resolve_node_ex(const char *normalized, struct vfs_node **out_node, int *mount_id_out)
{
    if (!vfs_ready || normalized == NULL || normalized[0] != '/' || out_node == NULL) {
        return -EINVAL;
    }

    const char *rel = NULL;
    struct vfs_node *cur = find_mount_for_path(normalized, &rel, mount_id_out);
    if (cur == NULL) { return -ENOENT; }

    const char *p = rel;
    while (*p != '\0') {
        if (cur->type != VFS_TYPE_DIR) {
            vfs_node_unref(cur);
            return -ENOTDIR;
        }
        if (cur->ops == NULL || cur->ops->lookup == NULL) {
            vfs_node_unref(cur);
            return -ENOTSUP;
        }

        const char *slash = p;
        while (*slash != '\0' && *slash != '/') { slash++; }

        size_t seg_len = (size_t)(slash - p);
        if (seg_len == 0 || seg_len > VFS_NAME_MAX) {
            vfs_node_unref(cur);
            return -EINVAL;
        }

        char name[VFS_NAME_MAX + 1U];
        memcpy(name, p, seg_len);
        name[seg_len] = '\0';

        struct vfs_node *next = NULL;
        int rc = cur->ops->lookup(cur, name, &next);
        vfs_node_unref(cur);
        if (rc < 0) { return rc; }

        cur = next;
        p = (*slash == '/') ? (slash + 1) : slash;
    }

    *out_node = cur;
    return 0;
}

static int resolve_node(const char *normalized, struct vfs_node **out_node)
{
    return resolve_node_ex(normalized, out_node, NULL);
}

static int resolve_parent_ex(
    const char *normalized,
    struct vfs_node **parent_out,
    char *leaf_out,
    size_t leaf_cap,
    int *mount_id_out
)
{
    if (normalized == NULL || normalized[0] != '/' || normalized[1] == '\0') {
        return -EINVAL;
    }

    const char *last_slash = normalized;
    for (const char *p = normalized; *p != '\0'; p++) {
        if (*p == '/') { last_slash = p; }
    }

    const char *leaf = last_slash + 1;
    size_t leaf_len = strlen(leaf);
    if (leaf_len == 0 || leaf_len >= leaf_cap || leaf_len > VFS_NAME_MAX) {
        return -EINVAL;
    }

    char parent_path[VFS_PATH_MAX];
    if (last_slash == normalized) {
        parent_path[0] = '/';
        parent_path[1] = '\0';
    } else {
        size_t parent_len = (size_t)(last_slash - normalized);
        if (parent_len >= sizeof(parent_path)) { return -ENAMETOOLONG; }
        memcpy(parent_path, normalized, parent_len);
        parent_path[parent_len] = '\0';
    }

    struct vfs_node *parent = NULL;
    int rc = resolve_node_ex(parent_path, &parent, mount_id_out);
    if (rc < 0) { return rc; }

    if (parent->type != VFS_TYPE_DIR) {
        vfs_node_unref(parent);
        return -ENOTDIR;
    }

    strlcpy(leaf_out, leaf, leaf_cap);
    *parent_out = parent;
    return 0;
}

static int resolve_parent(
    const char *normalized,
    struct vfs_node **parent_out,
    char *leaf_out,
    size_t leaf_cap
)
{
    return resolve_parent_ex(normalized, parent_out, leaf_out, leaf_cap, NULL);
}

static struct vfs_file *fd_get_file(struct vfs_fd_table *table, int fd)
{
    if (table == NULL || fd < 0 || (size_t)fd >= VFS_MAX_FDS) { return NULL; }
    uint64_t irq = spinlock_irq_save(&table->lock);
    struct vfs_file *file = table->entries[fd];
    if (file != NULL) { vfs_file_ref(file); }
    spinlock_irq_restore(&table->lock, irq);
    return file;
}


static bool vfs_is_mount_vnode(const struct vfs_node *node)
{
    if (node == NULL) { return false; }
    if (node == root_vnode) { return true; }
    uint64_t irq = spinlock_irq_save(&mount_lock);
    bool is_mp = false;
    for (size_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!mounts[i].active) { continue; }
        if (mounts[i].root == node || mounts[i].mountpoint == node) {
            is_mp = true;
            break;
        }
    }
    spinlock_irq_restore(&mount_lock, irq);
    return is_mp;
}

static int step_vnode(
    struct vfs_node *cur,
    int cur_mount,
    const char *name,
    struct vfs_node **next_out,
    int *next_mount_out
)
{
    if (cur == NULL || name == NULL || next_out == NULL) { return -EINVAL; }
    if (cur->type != VFS_TYPE_DIR) { return -ENOTDIR; }

    if (strcmp(name, ".") == 0) {
        vfs_node_ref(cur);
        *next_out = cur;
        if (next_mount_out != NULL) { *next_mount_out = cur_mount; }
        return 0;
    }

    if (strcmp(name, "..") == 0) {
        if (cur == root_vnode) {
            vfs_node_ref(root_vnode);
            *next_out = root_vnode;
            if (next_mount_out != NULL) { *next_mount_out = 0; }
            return 0;
        }
        uint64_t irq = spinlock_irq_save(&mount_lock);
        if (cur_mount > 0 && (size_t)cur_mount < VFS_MAX_MOUNTS &&
            mounts[cur_mount].active && mounts[cur_mount].root == cur &&
            mounts[cur_mount].parent != NULL) {
            struct vfs_node *parent = mounts[cur_mount].parent;
            int pmnt = mounts[cur_mount].parent_mount;
            vfs_node_ref(parent);
            spinlock_irq_restore(&mount_lock, irq);
            *next_out = parent;
            if (next_mount_out != NULL) { *next_mount_out = (pmnt >= 0) ? pmnt : 0; }
            return 0;
        }
        spinlock_irq_restore(&mount_lock, irq);

        if (cur->ops == NULL || cur->ops->lookup == NULL) { return -ENOTSUP; }
        struct vfs_node *parent = NULL;
        int rc = cur->ops->lookup(cur, "..", &parent);
        if (rc < 0) { return rc; }
        *next_out = parent;
        if (next_mount_out != NULL) { *next_mount_out = cur_mount; }
        return 0;
    }

    if (cur->ops == NULL || cur->ops->lookup == NULL) { return -ENOTSUP; }
    struct vfs_node *next = NULL;
    int rc = cur->ops->lookup(cur, name, &next);
    if (rc < 0) { return rc; }

    int next_mnt = cur_mount;
    uint64_t irq = spinlock_irq_save(&mount_lock);
    for (size_t i = 1U; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].active && mounts[i].mountpoint == next && mounts[i].root != NULL) {
            struct vfs_node *mroot = mounts[i].root;
            vfs_node_ref(mroot);
            spinlock_irq_restore(&mount_lock, irq);
            vfs_node_unref(next);
            *next_out = mroot;
            if (next_mount_out != NULL) { *next_mount_out = (int)i; }
            return 0;
        }
    }
    spinlock_irq_restore(&mount_lock, irq);

    *next_out = next;
    if (next_mount_out != NULL) { *next_mount_out = next_mnt; }
    return 0;
}

static int resolve_start_dir(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    struct vfs_node **start_out,
    int *mount_out
)
{
    if (path[0] == '/') {
        vfs_node_ref(root_vnode);
        *start_out = root_vnode;
        *mount_out = 0;
        return 0;
    }

    if (dirfd == VFS_AT_FDCWD) {
        const char *base_cwd = (cwd != NULL && cwd[0] == '/') ? cwd : "/";
        char norm_cwd[VFS_PATH_MAX];
        int rc = vfs_normalize_path("/", base_cwd, norm_cwd, sizeof(norm_cwd));
        if (rc < 0) { return rc; }
        return resolve_node_ex(norm_cwd, start_out, mount_out);
    }

    struct vfs_file *df = fd_get_file(table, dirfd);
    if (df == NULL) { return -EBADF; }
    if (df->node == NULL || df->node->type != VFS_TYPE_DIR) {
        vfs_file_unref(df);
        return -ENOTDIR;
    }

    struct vfs_node *node = df->node;
    int mnt = (df->mount_id >= 0) ? df->mount_id : 0;
    vfs_node_ref(node);
    vfs_file_unref(df);

    *start_out = node;
    *mount_out = mnt;
    return 0;
}

static int resolve_at_ex(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    struct vfs_node **out_node,
    int *mount_id_out
)
{
    if (!vfs_ready || path == NULL || out_node == NULL) { return -EINVAL; }
    if (path[0] == '\0') { return -ENOENT; }

    struct vfs_node *cur = NULL;
    int cur_mnt = 0;
    int rc = resolve_start_dir(table, cwd, dirfd, path, &cur, &cur_mnt);
    if (rc < 0) { return rc; }

    const char *p = path;
    bool trailing_slash = false;
    while (*p != '\0') {
        while (*p == '/') { p++; }
        if (*p == '\0') {
            trailing_slash = true;
            break;
        }

        const char *start = p;
        while (*p != '\0' && *p != '/') { p++; }
        size_t seg_len = (size_t)(p - start);
        if (seg_len > VFS_NAME_MAX) {
            vfs_node_unref(cur);
            return -ENAMETOOLONG;
        }

        char comp[VFS_NAME_MAX + 1U];
        memcpy(comp, start, seg_len);
        comp[seg_len] = '\0';

        struct vfs_node *next = NULL;
        int next_mnt = cur_mnt;
        rc = step_vnode(cur, cur_mnt, comp, &next, &next_mnt);
        vfs_node_unref(cur);
        if (rc < 0) { return rc; }

        cur = next;
        cur_mnt = next_mnt;

        if (*p == '/') {
            while (*p == '/') { p++; }
            if (*p == '\0') { trailing_slash = true; }
        }
    }

    if (trailing_slash && cur->type != VFS_TYPE_DIR) {
        vfs_node_unref(cur);
        return -ENOTDIR;
    }

    *out_node = cur;
    if (mount_id_out != NULL) { *mount_id_out = cur_mnt; }
    return 0;
}

static int resolve_parent_at_ex(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    struct vfs_node **parent_out,
    char *leaf_out,
    size_t leaf_cap,
    int *mount_id_out,
    bool *had_trailing_slash_out
)
{
    if (!vfs_ready || path == NULL || parent_out == NULL || leaf_out == NULL || leaf_cap < 2U) {
        return -EINVAL;
    }
    if (path[0] == '\0') { return -ENOENT; }

    size_t len = strlen(path);
    bool trailing_slash = false;
    while (len > 0U && path[len - 1U] == '/') {
        trailing_slash = true;
        len--;
    }
    if (had_trailing_slash_out != NULL) { *had_trailing_slash_out = trailing_slash; }

    /* Path consisted only of "/" characters -> refers to root itself, no parent/leaf. */
    if (len == 0U) { return -EBUSY; }

    /* Find the last slash before the final component. */
    size_t last_slash = len;
    for (size_t i = len; i > 0U; i--) {
        if (path[i - 1U] == '/') {
            last_slash = i - 1U;
            break;
        }
    }

    const char *leaf = (last_slash == len) ? path : (path + last_slash + 1U);
    size_t leaf_len = (last_slash == len) ? len : (len - last_slash - 1U);
    if (leaf_len == 0U || leaf_len > VFS_NAME_MAX || leaf_len >= leaf_cap) {
        return -ENAMETOOLONG;
    }

    struct vfs_node *parent = NULL;
    int parent_mnt = 0;
    int rc = 0;

    if (last_slash == len) {
        /* Single relative component: parent is dirfd (or cwd). */
        rc = resolve_start_dir(table, cwd, dirfd, path, &parent, &parent_mnt);
    } else if (last_slash == 0U) {
        /* "/leaf" -> parent is root. */
        vfs_node_ref(root_vnode);
        parent = root_vnode;
        parent_mnt = 0;
    } else {
        if (last_slash >= VFS_PATH_MAX) { return -ENAMETOOLONG; }
        char dir_prefix[VFS_PATH_MAX];
        memcpy(dir_prefix, path, last_slash);
        dir_prefix[last_slash] = '\0';
        rc = resolve_at_ex(table, cwd, dirfd, dir_prefix, &parent, &parent_mnt);
    }

    if (rc < 0) { return rc; }
    if (parent->type != VFS_TYPE_DIR) {
        vfs_node_unref(parent);
        return -ENOTDIR;
    }

    memcpy(leaf_out, leaf, leaf_len);
    leaf_out[leaf_len] = '\0';
    *parent_out = parent;
    if (mount_id_out != NULL) { *mount_id_out = parent_mnt; }
    return 0;
}

static bool is_vnode_ancestor(struct vfs_node *ancestor, struct vfs_node *desc, int desc_mnt)
{
    if (ancestor == NULL || desc == NULL) { return false; }
    if (ancestor == desc) { return true; }

    struct vfs_node *cur = desc;
    int cur_mnt = desc_mnt;
    vfs_node_ref(cur);

    for (size_t depth = 0; depth < 64U; depth++) {
        if (cur == root_vnode) {
            vfs_node_unref(cur);
            return (ancestor == root_vnode);
        }
        struct vfs_node *parent = NULL;
        int pmnt = cur_mnt;
        int rc = step_vnode(cur, cur_mnt, "..", &parent, &pmnt);
        vfs_node_unref(cur);
        if (rc < 0 || parent == NULL) { return false; }
        if (parent == ancestor) {
            vfs_node_unref(parent);
            return true;
        }
        if (parent == cur) {
            vfs_node_unref(parent);
            return false;
        }
        cur = parent;
        cur_mnt = pmnt;
    }

    vfs_node_unref(cur);
    return false;
}

int vfs_openat(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    uint32_t flags,
    uint32_t mode
)
{
    if (!vfs_ready || table == NULL || path == NULL) { return -EINVAL; }
    if (path[0] == '\0') { return -ENOENT; }

    struct vfs_node *node = NULL;
    int node_mnt = 0;
    int rc = resolve_at_ex(table, cwd, dirfd, path, &node, &node_mnt);

    if (rc == 0) {
        if ((flags & VFS_O_CREAT) != 0 && (flags & VFS_O_EXCL) != 0) {
            vfs_node_unref(node);
            return -EEXIST;
        }
    } else if (rc == -ENOENT && (flags & VFS_O_CREAT) != 0) {
        struct vfs_node *parent = NULL;
        char leaf[VFS_NAME_MAX + 1U];
        bool trailing_slash = false;
        rc = resolve_parent_at_ex(table, cwd, dirfd, path, &parent, leaf, sizeof(leaf),
                                  &node_mnt, &trailing_slash);
        if (rc < 0) { return rc; }
        if (trailing_slash || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
            vfs_node_unref(parent);
            return -EISDIR;
        }
        if (parent->ops == NULL || parent->ops->create == NULL) {
            vfs_node_unref(parent);
            return -EROFS;
        }
        rc = parent->ops->create(parent, leaf, mode == 0 ? 0644U : mode, &node);
        vfs_node_unref(parent);
        if (rc < 0) { return rc; }
    } else {
        return rc;
    }

    uint32_t acc = flags & VFS_O_ACCMODE;
    if ((flags & VFS_O_DIRECTORY) != 0 && node->type != VFS_TYPE_DIR) {
        vfs_node_unref(node);
        return -ENOTDIR;
    }

    if (node->type == VFS_TYPE_DIR &&
        (acc == VFS_O_WRONLY || acc == VFS_O_RDWR || (flags & VFS_O_TRUNC) != 0)) {
        vfs_node_unref(node);
        return -EISDIR;
    }

    if ((flags & VFS_O_TRUNC) != 0 &&
        (acc == VFS_O_WRONLY || acc == VFS_O_RDWR) &&
        node->type == VFS_TYPE_FILE) {
        if (node->ops != NULL && node->ops->truncate != NULL) {
            rc = node->ops->truncate(node, 0);
            if (rc < 0) {
                vfs_node_unref(node);
                return rc;
            }
        }
    }

    if (node->ops != NULL && node->ops->open != NULL) {
        struct vfs_node *replacement = NULL;
        rc = node->ops->open(node, flags, &replacement);
        if (rc < 0) {
            vfs_node_unref(node);
            return rc;
        }
        if (replacement != NULL) {
            vfs_node_unref(node);
            node = replacement;
        }
    }

    struct vfs_file *file = (struct vfs_file *)kcalloc(1U, sizeof(struct vfs_file));
    if (file == NULL) {
        vfs_node_unref(node);
        return -ENOMEM;
    }

    file->node = node;
    file->offset = ((flags & VFS_O_APPEND) != 0) ? node->size : 0;
    file->flags = flags;
    file->refcount = 1U;
    file->mount_id = node_mnt;
    spinlock_init(&file->lock);

    uint64_t irq = spinlock_irq_save(&table->lock);
    int fd = -EMFILE;
    for (size_t i = 0; i < VFS_MAX_FDS; i++) {
        if (table->entries[i] == NULL) {
            table->entries[i] = file;
            table->fd_flags[i] = ((flags & VFS_O_CLOEXEC) != 0U) ? VFS_FD_CLOEXEC : 0U;
            fd = (int)i;
            break;
        }
    }
    spinlock_irq_restore(&table->lock, irq);

    if (fd < 0) { vfs_file_unref(file); }
    return fd;
}

int vfs_fstatat(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    struct vfs_stat *out,
    uint32_t flags
)
{
    if (!vfs_ready || path == NULL || out == NULL) { return -EINVAL; }

    if (path[0] == '\0') {
        if ((flags & VFS_AT_EMPTY_PATH) == 0U) { return -ENOENT; }
        if (dirfd == VFS_AT_FDCWD) {
            const char *base_cwd = (cwd != NULL && cwd[0] == '/') ? cwd : "/";
            return vfs_stat("/", base_cwd, out);
        }
        return vfs_fstat(table, dirfd, out);
    }

    struct vfs_node *node = NULL;
    int rc = resolve_at_ex(table, cwd, dirfd, path, &node, NULL);
    if (rc < 0) { return rc; }

    out->st_ino = node->ino;
    out->st_mode = node->mode;
    out->st_type = node->type;
    out->st_size = node->size;
    out->st_nlink = node->nlink;
    out->st_mtime = node->mtime;

    vfs_node_unref(node);
    return 0;
}

int vfs_mkdirat(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    uint32_t mode
)
{
    if (!vfs_ready || path == NULL) { return -EINVAL; }

    struct vfs_node *parent = NULL;
    char leaf[VFS_NAME_MAX + 1U];
    int rc = resolve_parent_at_ex(table, cwd, dirfd, path, &parent, leaf, sizeof(leaf), NULL, NULL);
    if (rc == -EBUSY) { return -EEXIST; }
    if (rc < 0) { return rc; }

    if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        vfs_node_unref(parent);
        return -EEXIST;
    }
    if (parent->ops == NULL || parent->ops->mkdir == NULL) {
        vfs_node_unref(parent);
        return -EROFS;
    }

    struct vfs_node *created = NULL;
    rc = parent->ops->mkdir(parent, leaf, mode == 0 ? 0755U : mode, &created);
    vfs_node_unref(parent);
    if (rc == 0 && created != NULL) { vfs_node_unref(created); }
    return rc;
}

int vfs_unlinkat(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    uint32_t flags
)
{
    if (!vfs_ready || path == NULL) { return -EINVAL; }
    if ((flags & ~VFS_AT_REMOVEDIR) != 0U) { return -EINVAL; }

    bool remove_dir = (flags & VFS_AT_REMOVEDIR) != 0U;
    struct vfs_node *parent = NULL;
    char leaf[VFS_NAME_MAX + 1U];
    int parent_mnt = 0;
    bool trailing_slash = false;
    int rc = resolve_parent_at_ex(table, cwd, dirfd, path, &parent, leaf, sizeof(leaf),
                                  &parent_mnt, &trailing_slash);
    if (rc == -EBUSY) { return remove_dir ? -EBUSY : -EISDIR; }
    if (rc < 0) { return rc; }

    if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        vfs_node_unref(parent);
        return remove_dir ? -EINVAL : -EISDIR;
    }

    if (remove_dir) {
        struct vfs_node *target = NULL;
        int target_mnt = parent_mnt;
        if (step_vnode(parent, parent_mnt, leaf, &target, &target_mnt) == 0) {
            bool busy = vfs_is_mount_vnode(target);
            vfs_node_unref(target);
            if (busy) {
                vfs_node_unref(parent);
                return -EBUSY;
            }
        }
        if (parent->ops == NULL || parent->ops->rmdir == NULL) {
            vfs_node_unref(parent);
            return -EROFS;
        }
        rc = parent->ops->rmdir(parent, leaf);
        vfs_node_unref(parent);
        return rc;
    }

    if (trailing_slash) {
        vfs_node_unref(parent);
        return -EISDIR;
    }
    if (parent->ops == NULL || parent->ops->unlink == NULL) {
        vfs_node_unref(parent);
        return -EROFS;
    }
    rc = parent->ops->unlink(parent, leaf);
    vfs_node_unref(parent);
    return rc;
}

int vfs_faccessat(
    struct vfs_fd_table *table,
    const char *cwd,
    int dirfd,
    const char *path,
    int mode,
    uint32_t flags
)
{
    (void)mode;
    struct vfs_stat st;
    return vfs_fstatat(table, cwd, dirfd, path, &st, flags);
}

int vfs_renameat(
    struct vfs_fd_table *table,
    const char *cwd,
    int olddirfd,
    const char *oldpath,
    int newdirfd,
    const char *newpath
)
{
    if (!vfs_ready || oldpath == NULL || newpath == NULL) { return -EINVAL; }

    struct vfs_node *old_parent = NULL;
    struct vfs_node *new_parent = NULL;
    char old_leaf[VFS_NAME_MAX + 1U];
    char new_leaf[VFS_NAME_MAX + 1U];
    int old_mount = -1;
    int new_mount = -1;

    int rc = resolve_parent_at_ex(table, cwd, olddirfd, oldpath, &old_parent,
                                  old_leaf, sizeof(old_leaf), &old_mount, NULL);
    if (rc < 0) { return rc; }

    rc = resolve_parent_at_ex(table, cwd, newdirfd, newpath, &new_parent,
                              new_leaf, sizeof(new_leaf), &new_mount, NULL);
    if (rc < 0) {
        vfs_node_unref(old_parent);
        return rc;
    }

    if (strcmp(old_leaf, ".") == 0 || strcmp(old_leaf, "..") == 0 ||
        strcmp(new_leaf, ".") == 0 || strcmp(new_leaf, "..") == 0) {
        vfs_node_unref(new_parent);
        vfs_node_unref(old_parent);
        return -EINVAL;
    }

    if (old_mount != new_mount) {
        vfs_node_unref(new_parent);
        vfs_node_unref(old_parent);
        return -EXDEV;
    }

    /* Probe source node to verify existence, mountpoint safety, and directory cycle safety. */
    struct vfs_node *src_node = NULL;
    int src_mnt = old_mount;
    rc = step_vnode(old_parent, old_mount, old_leaf, &src_node, &src_mnt);
    if (rc < 0) {
        vfs_node_unref(new_parent);
        vfs_node_unref(old_parent);
        return rc;
    }

    if (vfs_is_mount_vnode(src_node)) {
        vfs_node_unref(src_node);
        vfs_node_unref(new_parent);
        vfs_node_unref(old_parent);
        return -EBUSY;
    }

    if (old_parent == new_parent && strcmp(old_leaf, new_leaf) == 0) {
        vfs_node_unref(src_node);
        vfs_node_unref(new_parent);
        vfs_node_unref(old_parent);
        return 0;
    }

    /* Reject renaming a directory into itself or any of its descendants. */
    if (src_node->type == VFS_TYPE_DIR && is_vnode_ancestor(src_node, new_parent, new_mount)) {
        vfs_node_unref(src_node);
        vfs_node_unref(new_parent);
        vfs_node_unref(old_parent);
        return -EINVAL;
    }

    /* Also reject overwriting an active mountpoint. */
    struct vfs_node *dst_node = NULL;
    int dst_mnt = new_mount;
    if (step_vnode(new_parent, new_mount, new_leaf, &dst_node, &dst_mnt) == 0) {
        bool busy = vfs_is_mount_vnode(dst_node);
        vfs_node_unref(dst_node);
        if (busy) {
            vfs_node_unref(src_node);
            vfs_node_unref(new_parent);
            vfs_node_unref(old_parent);
            return -EBUSY;
        }
    }

    vfs_node_unref(src_node);

    if (old_parent->ops == NULL || old_parent->ops->rename == NULL) {
        vfs_node_unref(new_parent);
        vfs_node_unref(old_parent);
        return -ENOTSUP;
    }

    rc = old_parent->ops->rename(old_parent, old_leaf, new_parent, new_leaf);
    vfs_node_unref(new_parent);
    vfs_node_unref(old_parent);
    return rc;
}

int vfs_open(
    struct vfs_fd_table *table,
    const char *cwd,
    const char *path,
    uint32_t flags,
    uint32_t mode
)
{
    return vfs_openat(table, cwd, VFS_AT_FDCWD, path, flags, mode);
}

int vfs_close(struct vfs_fd_table *table, int fd)
{
    if (!vfs_ready || table == NULL || fd < 0 || (size_t)fd >= VFS_MAX_FDS) { return -EBADF; }

    uint64_t irq = spinlock_irq_save(&table->lock);
    struct vfs_file *file = table->entries[fd];
    table->entries[fd] = NULL;
    table->fd_flags[fd] = 0U;
    spinlock_irq_restore(&table->lock, irq);

    if (file == NULL) { return -EBADF; }
    vfs_file_unref(file);
    return 0;
}

int64_t vfs_read(struct vfs_fd_table *table, int fd, void *buf, size_t count)
{
    if (!vfs_ready || (count > 0 && buf == NULL)) { return -EINVAL; }

    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }

    uint32_t acc = file->flags & VFS_O_ACCMODE;
    if (acc == VFS_O_WRONLY) { vfs_file_unref(file); return -EBADF; }
    if (file->node->type == VFS_TYPE_DIR) { vfs_file_unref(file); return -EISDIR; }
    if (file->node->ops == NULL || file->node->ops->read == NULL) {
        vfs_file_unref(file);
        return -EINVAL;
    }

    uint64_t irq = spinlock_irq_save(&file->lock);
    uint64_t off = file->offset;
    uint32_t fl = file->flags;
    spinlock_irq_restore(&file->lock, irq);

    if ((fl & VFS_O_NONBLOCK) != 0U &&
        (file->node->type == VFS_TYPE_CHARDEV || file->node->type == VFS_TYPE_PIPE) &&
        file->node->ops->poll != NULL) {
        int rev = file->node->ops->poll(file->node, 0x0001U);
        if ((rev & (0x0001 | 0x0010 | 0x0008)) == 0) {
            vfs_file_unref(file);
            return -EAGAIN;
        }
    }

    int64_t n = file->node->ops->read(file->node, off, buf, count);
    if (n > 0) {
        irq = spinlock_irq_save(&file->lock);
        file->offset = off + (uint64_t)n;
        spinlock_irq_restore(&file->lock, irq);
    }

    vfs_file_unref(file);
    return n;
}

int64_t vfs_write(struct vfs_fd_table *table, int fd, const void *buf, size_t count)
{
    if (!vfs_ready || (count > 0 && buf == NULL)) { return -EINVAL; }

    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }

    uint32_t acc = file->flags & VFS_O_ACCMODE;
    if (acc != VFS_O_WRONLY && acc != VFS_O_RDWR) { vfs_file_unref(file); return -EBADF; }
    if (file->node->type == VFS_TYPE_DIR) { vfs_file_unref(file); return -EISDIR; }
    if (file->node->ops == NULL || file->node->ops->write == NULL) {
        vfs_file_unref(file);
        return -EROFS;
    }

    uint64_t irq = spinlock_irq_save(&file->lock);
    if ((file->flags & VFS_O_APPEND) != 0) {
        file->offset = file->node->size;
    }
    uint64_t off = file->offset;
    spinlock_irq_restore(&file->lock, irq);

    int64_t n = file->node->ops->write(file->node, off, buf, count);
    if (n > 0) {
        irq = spinlock_irq_save(&file->lock);
        file->offset = off + (uint64_t)n;
        spinlock_irq_restore(&file->lock, irq);
    }

    vfs_file_unref(file);
    return n;
}

int64_t vfs_lseek(struct vfs_fd_table *table, int fd, int64_t offset, int whence)
{
    if (!vfs_ready) { return -EINVAL; }
    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }
    if (file->node == NULL || file->node->type == VFS_TYPE_PIPE || file->node->type == VFS_TYPE_SOCKET) {
        vfs_file_unref(file);
        return -ESPIPE;
    }

    uint64_t irq = spinlock_irq_save(&file->lock);
    int64_t base = 0;
    if (whence == VFS_SEEK_SET) { base = 0; }
    else if (whence == VFS_SEEK_CUR) { base = (int64_t)file->offset; }
    else if (whence == VFS_SEEK_END) { base = (int64_t)file->node->size; }
    else {
        spinlock_irq_restore(&file->lock, irq);
        vfs_file_unref(file);
        return -EINVAL;
    }

    int64_t target = base + offset;
    if (target < 0) {
        spinlock_irq_restore(&file->lock, irq);
        vfs_file_unref(file);
        return -EINVAL;
    }

    file->offset = (uint64_t)target;
    spinlock_irq_restore(&file->lock, irq);
    vfs_file_unref(file);
    return target;
}

int vfs_dup(struct vfs_fd_table *table, int oldfd)
{
    if (!vfs_ready || table == NULL || oldfd < 0 || (size_t)oldfd >= VFS_MAX_FDS) { return -EBADF; }
    uint64_t irq = spinlock_irq_save(&table->lock);
    struct vfs_file *file = table->entries[oldfd];
    if (file == NULL) { spinlock_irq_restore(&table->lock, irq); return -EBADF; }

    int newfd = -EMFILE;
    for (size_t i = 0; i < VFS_MAX_FDS; i++) {
        if (table->entries[i] == NULL) {
            vfs_file_ref(file);
            table->entries[i] = file;
            table->fd_flags[i] = 0U;
            newfd = (int)i;
            break;
        }
    }
    spinlock_irq_restore(&table->lock, irq);
    return newfd;
}

int vfs_dup2(struct vfs_fd_table *table, int oldfd, int newfd)
{
    if (!vfs_ready || table == NULL ||
        oldfd < 0 || (size_t)oldfd >= VFS_MAX_FDS ||
        newfd < 0 || (size_t)newfd >= VFS_MAX_FDS) { return -EBADF; }

    uint64_t irq = spinlock_irq_save(&table->lock);
    struct vfs_file *src = table->entries[oldfd];
    if (src == NULL) { spinlock_irq_restore(&table->lock, irq); return -EBADF; }
    if (oldfd == newfd) { spinlock_irq_restore(&table->lock, irq); return newfd; }

    struct vfs_file *replaced = table->entries[newfd];
    vfs_file_ref(src);
    table->entries[newfd] = src;
    table->fd_flags[newfd] = 0U;
    spinlock_irq_restore(&table->lock, irq);

    if (replaced != NULL) { vfs_file_unref(replaced); }
    return newfd;
}

int vfs_stat(const char *cwd, const char *path, struct vfs_stat *out)
{
    if (!vfs_ready || path == NULL || out == NULL) { return -EINVAL; }

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    struct vfs_node *node = NULL;
    rc = resolve_node(normalized, &node);
    if (rc < 0) { return rc; }

    out->st_ino = node->ino;
    out->st_mode = node->mode;
    out->st_type = node->type;
    out->st_size = node->size;
    out->st_nlink = node->nlink;
    out->st_mtime = node->mtime;

    vfs_node_unref(node);
    return 0;
}

int vfs_mkdir(const char *cwd, const char *path, uint32_t mode)
{
    if (!vfs_ready || path == NULL) { return -EINVAL; }

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }
    if (normalized[0] == '/' && normalized[1] == '\0') { return -EEXIST; }

    struct vfs_node *parent = NULL;
    char leaf[VFS_NAME_MAX + 1U];
    rc = resolve_parent(normalized, &parent, leaf, sizeof(leaf));
    if (rc < 0) { return rc; }
    if (parent->ops == NULL || parent->ops->mkdir == NULL) {
        vfs_node_unref(parent);
        return -EROFS;
    }

    struct vfs_node *created = NULL;
    rc = parent->ops->mkdir(parent, leaf, mode == 0 ? 0755U : mode, &created);
    vfs_node_unref(parent);
    if (rc == 0 && created != NULL) { vfs_node_unref(created); }
    return rc;
}

int vfs_link(const char *cwd, const char *oldpath, const char *newpath)
{
    if (!vfs_ready || oldpath == NULL || newpath == NULL) { return -EINVAL; }

    char old_norm[VFS_PATH_MAX];
    char new_norm[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, oldpath, old_norm, sizeof(old_norm));
    if (rc < 0) { return rc; }
    rc = vfs_normalize_path(cwd, newpath, new_norm, sizeof(new_norm));
    if (rc < 0) { return rc; }
    if (new_norm[0] == '/' && new_norm[1] == '\0') { return -EEXIST; }

    int old_mount = -1, new_mount = -1;
    struct vfs_node *target = NULL;
    rc = resolve_node_ex(old_norm, &target, &old_mount);
    if (rc < 0) { return rc; }
    if (target->type == VFS_TYPE_DIR) {
        vfs_node_unref(target);
        return -EPERM;
    }

    struct vfs_node *parent = NULL;
    char leaf[VFS_NAME_MAX + 1U];
    rc = resolve_parent_ex(new_norm, &parent, leaf, sizeof(leaf), &new_mount);
    if (rc < 0) {
        vfs_node_unref(target);
        return rc;
    }

    if (old_mount != new_mount) {
        vfs_node_unref(parent);
        vfs_node_unref(target);
        return -EXDEV;
    }

    if (parent->ops == NULL || parent->ops->link == NULL) {
        vfs_node_unref(parent);
        vfs_node_unref(target);
        return -ENOTSUP;
    }

    rc = parent->ops->link(parent, leaf, target);
    vfs_node_unref(parent);
    vfs_node_unref(target);
    return rc;
}

int vfs_unlink(const char *cwd, const char *path)
{
    if (!vfs_ready || path == NULL) { return -EINVAL; }

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }
    if (normalized[0] == '/' && normalized[1] == '\0') { return -EISDIR; }

    struct vfs_node *parent = NULL;
    char leaf[VFS_NAME_MAX + 1U];
    rc = resolve_parent(normalized, &parent, leaf, sizeof(leaf));
    if (rc < 0) { return rc; }
    if (parent->ops == NULL || parent->ops->unlink == NULL) {
        vfs_node_unref(parent);
        return -EROFS;
    }

    rc = parent->ops->unlink(parent, leaf);
    vfs_node_unref(parent);
    return rc;
}

int vfs_rmdir(const char *cwd, const char *path)
{
    if (!vfs_ready || path == NULL) { return -EINVAL; }

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }
    if (normalized[0] == '/' && normalized[1] == '\0') { return -EBUSY; }

    /* Reject removing an active mountpoint. */
    uint64_t irq = spinlock_irq_save(&mount_lock);
    for (size_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].active && strcmp(mounts[i].path, normalized) == 0) {
            spinlock_irq_restore(&mount_lock, irq);
            return -EBUSY;
        }
    }
    spinlock_irq_restore(&mount_lock, irq);

    struct vfs_node *parent = NULL;
    char leaf[VFS_NAME_MAX + 1U];
    rc = resolve_parent(normalized, &parent, leaf, sizeof(leaf));
    if (rc < 0) { return rc; }
    if (parent->ops == NULL || parent->ops->rmdir == NULL) {
        vfs_node_unref(parent);
        return -EROFS;
    }

    rc = parent->ops->rmdir(parent, leaf);
    vfs_node_unref(parent);
    return rc;
}


int vfs_ftruncate(struct vfs_fd_table *table, int fd, uint64_t new_size)
{
    if (!vfs_ready) { return -EINVAL; }
    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }

    uint32_t acc = file->flags & VFS_O_ACCMODE;
    if (acc != VFS_O_WRONLY && acc != VFS_O_RDWR) {
        vfs_file_unref(file);
        return -EINVAL;
    }
    if (file->node == NULL) {
        vfs_file_unref(file);
        return -EBADF;
    }
    if (file->node->type == VFS_TYPE_DIR) {
        vfs_file_unref(file);
        return -EISDIR;
    }
    if (file->node->type != VFS_TYPE_FILE) {
        vfs_file_unref(file);
        return -EINVAL;
    }
    if (file->node->ops == NULL || file->node->ops->truncate == NULL) {
        vfs_file_unref(file);
        return -EROFS;
    }

    int rc = file->node->ops->truncate(file->node, new_size);
    vfs_file_unref(file);
    return rc;
}

int vfs_rename(const char *cwd, const char *oldpath, const char *newpath)
{
    return vfs_renameat(NULL, cwd, VFS_AT_FDCWD, oldpath, VFS_AT_FDCWD, newpath);
}

int vfs_readdir(const char *cwd, const char *path, size_t index, struct vfs_dirent *out)
{
    if (!vfs_ready || path == NULL || out == NULL) { return -EINVAL; }

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    struct vfs_node *node = NULL;
    rc = resolve_node(normalized, &node);
    if (rc < 0) { return rc; }
    if (node->type != VFS_TYPE_DIR) { vfs_node_unref(node); return -ENOTDIR; }
    if (node->ops == NULL || node->ops->readdir == NULL) { vfs_node_unref(node); return -ENOTSUP; }

    rc = node->ops->readdir(node, index, out);
    vfs_node_unref(node);
    return rc;
}

void vfs_close_cloexec(struct vfs_fd_table *table)
{
    if (!vfs_ready || table == NULL) { return; }
    for (size_t i = 0; i < VFS_MAX_FDS; i++) {
        uint64_t irq = spinlock_irq_save(&table->lock);
        bool close_it = (table->entries[i] != NULL) &&
                        ((table->fd_flags[i] & VFS_FD_CLOEXEC) != 0U);
        spinlock_irq_restore(&table->lock, irq);
        if (close_it) {
            (void)vfs_close(table, (int)i);
        }
    }
}

int vfs_fstat(struct vfs_fd_table *table, int fd, struct vfs_stat *out)
{
    if (!vfs_ready || out == NULL) { return -EINVAL; }
    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }

    struct vfs_node *node = file->node;
    out->st_ino = node->ino;
    out->st_mode = node->mode;
    out->st_type = node->type;
    out->st_size = node->size;
    out->st_nlink = node->nlink;
    out->st_mtime = node->mtime;

    vfs_file_unref(file);
    return 0;
}

int vfs_fcntl(struct vfs_fd_table *table, int fd, int cmd, uint64_t arg)
{
    if (!vfs_ready || table == NULL || fd < 0 || (size_t)fd >= VFS_MAX_FDS) {
        return -EBADF;
    }

    uint64_t irq = spinlock_irq_save(&table->lock);
    struct vfs_file *file = table->entries[fd];
    if (file == NULL) {
        spinlock_irq_restore(&table->lock, irq);
        return -EBADF;
    }

    int rc = 0;
    switch (cmd) {
        case VFS_F_DUPFD:
        case VFS_F_DUPFD_CLOEXEC: {
            if (arg >= VFS_MAX_FDS) {
                rc = -EINVAL;
                break;
            }
            rc = -EMFILE;
            for (size_t i = (size_t)arg; i < VFS_MAX_FDS; i++) {
                if (table->entries[i] == NULL) {
                    vfs_file_ref(file);
                    table->entries[i] = file;
                    table->fd_flags[i] = (cmd == VFS_F_DUPFD_CLOEXEC) ? VFS_FD_CLOEXEC : 0U;
                    rc = (int)i;
                    break;
                }
            }
            break;
        }
        case VFS_F_GETFD:
            rc = (int)(table->fd_flags[fd] & VFS_FD_CLOEXEC);
            break;
        case VFS_F_SETFD:
            table->fd_flags[fd] = ((arg & VFS_FD_CLOEXEC) != 0U) ? VFS_FD_CLOEXEC : 0U;
            rc = 0;
            break;
        case VFS_F_GETFL:
            rc = (int)(file->flags & (VFS_O_ACCMODE | VFS_O_APPEND | VFS_O_NONBLOCK));
            break;
        case VFS_F_SETFL: {
            uint32_t mask = VFS_O_APPEND | VFS_O_NONBLOCK;
            uint64_t firq = spinlock_irq_save(&file->lock);
            file->flags = (file->flags & ~mask) | ((uint32_t)arg & mask);
            struct vfs_node *fn = file->node;
            spinlock_irq_restore(&file->lock, firq);
            if (fn != NULL && unix_socket_is_vnode(fn)) {
                unix_socket_set_nonblock(fn, ((uint32_t)arg & VFS_O_NONBLOCK) != 0U);
            }
            rc = 0;
            break;
        }
        default:
            rc = -EINVAL;
            break;
    }

    spinlock_irq_restore(&table->lock, irq);
    return rc;
}

int vfs_getdents(struct vfs_fd_table *table, int fd, struct vfs_dirent *out, size_t max_entries)
{
    if (!vfs_ready || out == NULL || max_entries == 0U) { return -EINVAL; }
    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }

    if (file->node->type != VFS_TYPE_DIR) {
        vfs_file_unref(file);
        return -ENOTDIR;
    }
    if (file->node->ops == NULL || file->node->ops->readdir == NULL) {
        vfs_file_unref(file);
        return -ENOTSUP;
    }

    size_t count = 0;
    uint64_t irq = spinlock_irq_save(&file->lock);
    while (count < max_entries) {
        int rc = file->node->ops->readdir(file->node, (size_t)file->offset, &out[count]);
        if (rc < 0) {
            break;
        }
        file->offset++;
        count++;
    }
    spinlock_irq_restore(&file->lock, irq);

    vfs_file_unref(file);
    return (int)count;
}

int vfs_is_tty(struct vfs_fd_table *table, int fd, const struct vfs_node *tty_vnode)
{
    if (!vfs_ready) { return -EBADF; }
    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }

    bool is_tty = (file->node == tty_vnode);
    vfs_file_unref(file);
    return is_tty ? 0 : -ENOTTY;
}

int64_t vfs_pread(struct vfs_fd_table *table, int fd, void *buf, size_t count, uint64_t offset)
{
    if (!vfs_ready || (count > 0 && buf == NULL)) { return -EINVAL; }
    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return -EBADF; }

    uint32_t acc = file->flags & VFS_O_ACCMODE;
    if (acc == VFS_O_WRONLY) { vfs_file_unref(file); return -EBADF; }
    if (file->node->type == VFS_TYPE_DIR) { vfs_file_unref(file); return -EISDIR; }
    if (file->node->ops == NULL || file->node->ops->read == NULL) {
        vfs_file_unref(file);
        return -EINVAL;
    }

    int64_t n = file->node->ops->read(file->node, offset, buf, count);
    vfs_file_unref(file);
    return n;
}

struct vfs_file *vfs_fd_get_file(struct vfs_fd_table *table, int fd)
{
    if (!vfs_ready) { return NULL; }
    return fd_get_file(table, fd);
}

void vfs_file_put(struct vfs_file *file)
{
    vfs_file_unref(file);
}

int vfs_poll_fd(struct vfs_fd_table *table, int fd, uint32_t events)
{
    if (!vfs_ready) { return 0x0020; }
    struct vfs_file *file = fd_get_file(table, fd);
    if (file == NULL) { return 0x0020; }

    int revents = 0;
    if (file->node != NULL && file->node->ops != NULL && file->node->ops->poll != NULL) {
        revents = file->node->ops->poll(file->node, events);
    } else {
        if ((events & 0x0001U) != 0U) { revents |= 0x0001; }
        if ((events & 0x0004U) != 0U) { revents |= 0x0004; }
    }
    vfs_file_unref(file);
    return revents;
}

int vfs_set_mtime(const char *cwd, const char *path, uint32_t mtime)
{
    if (!vfs_ready || path == NULL) { return -EINVAL; }
    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    struct vfs_node *node = NULL;
    rc = resolve_node(normalized, &node);
    if (rc < 0) { return rc; }
    node->mtime = mtime;
    vfs_node_unref(node);
    return 0;
}
