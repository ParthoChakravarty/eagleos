#ifndef EAGLEOS_VFS_H
#define EAGLEOS_VFS_H

#include <eagleos/spinlock.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VFS_NAME_MAX   63U
#define VFS_PATH_MAX   256U
#define VFS_MAX_FDS    64U
#define VFS_MAX_MOUNTS 12U

/* POSIX open(2) flags */
#define VFS_O_RDONLY  0x0000U
#define VFS_O_WRONLY  0x0001U
#define VFS_O_RDWR    0x0002U
#define VFS_O_ACCMODE 0x0003U
#define VFS_O_CREAT   0x0040U
#define VFS_O_EXCL    0x0080U
#define VFS_O_TRUNC   0x0200U
#define VFS_O_APPEND  0x0400U
#define VFS_O_NONBLOCK 0x0800U
#define VFS_O_DIRECTORY 0x10000U
#define VFS_O_CLOEXEC 0x80000U

/* POSIX *at() constants */
#define VFS_AT_FDCWD            (-100)
#define VFS_AT_SYMLINK_NOFOLLOW 0x100U
#define VFS_AT_REMOVEDIR        0x200U
#define VFS_AT_EACCESS          0x200U
#define VFS_AT_SYMLINK_FOLLOW   0x400U
#define VFS_AT_EMPTY_PATH       0x1000U

/* Per-FD flags */
#define VFS_FD_CLOEXEC 0x0001U

/* fcntl commands */
#define VFS_F_DUPFD         0
#define VFS_F_GETFD         1
#define VFS_F_SETFD         2
#define VFS_F_GETFL         3
#define VFS_F_SETFL         4
#define VFS_F_DUPFD_CLOEXEC 1030

/* POSIX lseek(2) whence */
#define VFS_SEEK_SET 0
#define VFS_SEEK_CUR 1
#define VFS_SEEK_END 2

enum vfs_node_type {
    VFS_TYPE_FILE = 1,
    VFS_TYPE_DIR = 2,
    VFS_TYPE_CHARDEV = 3,
    VFS_TYPE_PIPE = 4,
    VFS_TYPE_SOCKET = 5
};

struct vfs_node;

struct vfs_stat {
    uint64_t st_ino;
    uint32_t st_mode;
    enum vfs_node_type st_type;
    uint64_t st_size;
    uint32_t st_nlink;
    uint32_t st_mtime;
};

struct vfs_dirent {
    uint64_t ino;
    enum vfs_node_type type;
    uint32_t mode;
    uint64_t size;
    char name[VFS_NAME_MAX + 1U];
};

struct vfs_mount_info {
    char path[VFS_PATH_MAX];
    char fs_type[16];
    char device[32];
};

struct vfs_ops {
    int64_t (*read)(struct vfs_node *node, uint64_t offset, void *buf, size_t count);
    int64_t (*write)(struct vfs_node *node, uint64_t offset, const void *buf, size_t count);
    int (*truncate)(struct vfs_node *node, uint64_t new_size);
    int (*lookup)(struct vfs_node *dir, const char *name, struct vfs_node **out);
    int (*create)(struct vfs_node *dir, const char *name, uint32_t mode, struct vfs_node **out);
    int (*mkdir)(struct vfs_node *dir, const char *name, uint32_t mode, struct vfs_node **out);
    int (*link)(struct vfs_node *dir, const char *name, struct vfs_node *target);
    int (*unlink)(struct vfs_node *dir, const char *name);
    int (*rmdir)(struct vfs_node *dir, const char *name);
    int (*rename)(struct vfs_node *old_dir, const char *old_name,
                  struct vfs_node *new_dir, const char *new_name);
    int (*readdir)(struct vfs_node *dir, size_t index, struct vfs_dirent *out);
    int (*poll)(struct vfs_node *node, uint32_t events);
    int (*open)(struct vfs_node *node, uint32_t flags, struct vfs_node **replace_out);
    void (*release)(struct vfs_node *node);
};

struct vfs_node {
    uint64_t ino;
    enum vfs_node_type type;
    uint32_t mode;
    uint64_t size;
    uint32_t nlink;
    uint32_t mtime;
    uint32_t refcount;
    const struct vfs_ops *ops;
    struct vfs_node *parent;
    void *fs_data;
};

/* POSIX open file description (shared across dup/dup2/fork). */
struct vfs_file {
    struct vfs_node *node;
    uint64_t offset;
    uint32_t flags;
    uint32_t refcount;
    int mount_id;
    spinlock_t lock;
};

struct vfs_fd_table {
    struct vfs_file *entries[VFS_MAX_FDS];
    uint32_t fd_flags[VFS_MAX_FDS];
    uint32_t refcount;
    spinlock_t lock;
};

bool vfs_init(struct vfs_node *root_node);
bool vfs_is_initialized(void);
struct vfs_node *vfs_root(void);
struct vfs_fd_table *vfs_kernel_fd_table(void);

int vfs_mount(const char *path, struct vfs_node *fs_root, const char *fs_type, const char *device);
int vfs_umount(const char *path, bool force);
int vfs_umount_by_device_prefix(const char *dev_prefix);
bool vfs_is_mounted(const char *path);
size_t vfs_mount_count(void);
bool vfs_get_mount_info(size_t index, struct vfs_mount_info *out);

void vfs_node_ref(struct vfs_node *node);
void vfs_node_unref(struct vfs_node *node);

void vfs_fd_table_init(struct vfs_fd_table *table);
void vfs_fd_table_destroy(struct vfs_fd_table *table);
void vfs_close_cloexec(struct vfs_fd_table *table);
bool vfs_fd_table_attach_stdio(struct vfs_fd_table *table, struct vfs_node *console_node);
bool vfs_fd_table_clone(struct vfs_fd_table *dst, struct vfs_fd_table *src);
int vfs_install_vnode_fd(struct vfs_fd_table *table, struct vfs_node *node, uint32_t flags);

int vfs_normalize_path(const char *cwd, const char *path, char *out, size_t out_cap);

int vfs_open(
    struct vfs_fd_table *table,
    const char *cwd,
    const char *path,
    uint32_t flags,
    uint32_t mode
);
int vfs_close(struct vfs_fd_table *table, int fd);
int64_t vfs_read(struct vfs_fd_table *table, int fd, void *buf, size_t count);
int64_t vfs_write(struct vfs_fd_table *table, int fd, const void *buf, size_t count);
int64_t vfs_lseek(struct vfs_fd_table *table, int fd, int64_t offset, int whence);
int vfs_dup(struct vfs_fd_table *table, int oldfd);
int vfs_dup2(struct vfs_fd_table *table, int oldfd, int newfd);
int vfs_fstat(struct vfs_fd_table *table, int fd, struct vfs_stat *out);
int vfs_fcntl(struct vfs_fd_table *table, int fd, int cmd, uint64_t arg);
int vfs_getdents(struct vfs_fd_table *table, int fd, struct vfs_dirent *out, size_t max_entries);
int vfs_is_tty(struct vfs_fd_table *table, int fd, const struct vfs_node *tty_vnode);
int vfs_poll_fd(struct vfs_fd_table *table, int fd, uint32_t events);
struct vfs_file *vfs_fd_get_file(struct vfs_fd_table *table, int fd);
void vfs_file_put(struct vfs_file *file);
int64_t vfs_pread(struct vfs_fd_table *table, int fd, void *buf, size_t count, uint64_t offset);

int vfs_stat(const char *cwd, const char *path, struct vfs_stat *out);
int vfs_set_mtime(const char *cwd, const char *path, uint32_t mtime);
int vfs_mkdir(const char *cwd, const char *path, uint32_t mode);
int vfs_link(const char *cwd, const char *oldpath, const char *newpath);
int vfs_unlink(const char *cwd, const char *path);
int vfs_rmdir(const char *cwd, const char *path);
int vfs_ftruncate(struct vfs_fd_table *table, int fd, uint64_t new_size);
int vfs_rename(const char *cwd, const char *oldpath, const char *newpath);
int vfs_readdir(const char *cwd, const char *path, size_t index, struct vfs_dirent *out);

/* Native vnode-relative *at() operations (mount-crossing aware) */
int vfs_openat(struct vfs_fd_table *table, const char *cwd, int dirfd,
               const char *path, uint32_t flags, uint32_t mode);
int vfs_fstatat(struct vfs_fd_table *table, const char *cwd, int dirfd,
                const char *path, struct vfs_stat *out, uint32_t flags);
int vfs_mkdirat(struct vfs_fd_table *table, const char *cwd, int dirfd,
                const char *path, uint32_t mode);
int vfs_unlinkat(struct vfs_fd_table *table, const char *cwd, int dirfd,
                 const char *path, uint32_t flags);
int vfs_faccessat(struct vfs_fd_table *table, const char *cwd, int dirfd,
                  const char *path, int mode, uint32_t flags);
int vfs_renameat(struct vfs_fd_table *table, const char *cwd,
                 int olddirfd, const char *oldpath,
                 int newdirfd, const char *newpath);

#endif
