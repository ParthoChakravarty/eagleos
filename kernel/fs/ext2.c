#include <eagleos/ext2.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EXT2_SUPER_MAGIC     0xEF53U
#define EXT2_ROOT_INO        2U
#define EXT2_S_IFMT          0xF000U
#define EXT2_S_IFREG         0x8000U
#define EXT2_S_IFDIR         0x4000U

#define EXT2_FT_UNKNOWN      0U
#define EXT2_FT_REG_FILE     1U
#define EXT2_FT_DIR          2U

#define EXT2_CACHE_SIZE      128U
#define EXT2_MAX_BLOCK_SIZE  4096U

struct ext2_superblock {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    /* Dynamic revision (rev >= 1) fields */
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    uint8_t  s_rest[1024 - 136];
} __attribute__((packed));

_Static_assert(sizeof(struct ext2_superblock) == 1024U, "ext2_superblock must be 1024 bytes");

struct ext2_group_desc {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
    uint8_t  bg_reserved[12];
} __attribute__((packed));

_Static_assert(sizeof(struct ext2_group_desc) == 32U, "ext2_group_desc must be 32 bytes");

struct ext2_inode_disk {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;
    uint32_t i_faddr;
    uint8_t  i_osd2[12];
} __attribute__((packed));

_Static_assert(sizeof(struct ext2_inode_disk) == 128U, "ext2_inode_disk must be 128 bytes");

struct ext2_dir_entry {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed));

struct ext2_fs {
    struct blkdev *dev;
    spinlock_t lock;
    struct ext2_superblock sb;
    struct ext2_group_desc *bgdt;
    uint32_t block_size;
    uint32_t sectors_per_block;
    uint32_t inode_size;
    uint32_t first_ino;
    uint32_t bgdt_block;
    uint32_t bgdt_blocks;
    uint32_t num_groups;
    uint8_t *scratch_block;
    uint8_t *scratch_ind1;
    uint8_t *scratch_ind2;
    uint8_t *scratch_bmp;
    struct vfs_node *cache[EXT2_CACHE_SIZE];
};

struct ext2_node_data {
    struct ext2_fs *fs;
    uint32_t ino;
};

static const struct vfs_ops ext2_ops;

static uint16_t align4_u16(uint16_t n)
{
    return (uint16_t)((n + 3U) & ~3U);
}

static int ext2_read_block(struct ext2_fs *fs, uint32_t block_no, void *buf)
{
    if (block_no >= fs->sb.s_blocks_count) { return -EIO; }
    uint64_t lba = (uint64_t)block_no * (uint64_t)fs->sectors_per_block;
    return blkdev_read(fs->dev, lba, fs->sectors_per_block, buf);
}

static int ext2_write_block(struct ext2_fs *fs, uint32_t block_no, const void *buf)
{
    if (block_no >= fs->sb.s_blocks_count) { return -EIO; }
    uint64_t lba = (uint64_t)block_no * (uint64_t)fs->sectors_per_block;
    return blkdev_write(fs->dev, lba, fs->sectors_per_block, buf);
}

static int ext2_flush_superblock(struct ext2_fs *fs)
{
    /* Superblock is always at byte offset 1024 (LBA 2, 2 sectors). */
    return blkdev_write(fs->dev, 2ULL, 2U, &fs->sb);
}

static int ext2_flush_bgdt(struct ext2_fs *fs)
{
    uint8_t *src = (uint8_t *)fs->bgdt;
    for (uint32_t i = 0; i < fs->bgdt_blocks; i++) {
        int rc = ext2_write_block(fs, fs->bgdt_block + i, src + (size_t)i * fs->block_size);
        if (rc < 0) { return rc; }
    }
    return 0;
}

static int ext2_read_inode(struct ext2_fs *fs, uint32_t ino, struct ext2_inode_disk *out)
{
    if (ino == 0U || ino > fs->sb.s_inodes_count) { return -EINVAL; }

    uint32_t group = (ino - 1U) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1U) % fs->sb.s_inodes_per_group;
    if (group >= fs->num_groups) { return -EINVAL; }

    uint32_t byte_off = index * fs->inode_size;
    uint32_t blk = fs->bgdt[group].bg_inode_table + (byte_off / fs->block_size);
    uint32_t off_in_blk = byte_off % fs->block_size;

    int rc = ext2_read_block(fs, blk, fs->scratch_block);
    if (rc < 0) { return rc; }

    memcpy(out, fs->scratch_block + off_in_blk, sizeof(struct ext2_inode_disk));
    return 0;
}

static int ext2_write_inode(struct ext2_fs *fs, uint32_t ino, const struct ext2_inode_disk *in)
{
    if (ino == 0U || ino > fs->sb.s_inodes_count) { return -EINVAL; }

    uint32_t group = (ino - 1U) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1U) % fs->sb.s_inodes_per_group;
    if (group >= fs->num_groups) { return -EINVAL; }

    uint32_t byte_off = index * fs->inode_size;
    uint32_t blk = fs->bgdt[group].bg_inode_table + (byte_off / fs->block_size);
    uint32_t off_in_blk = byte_off % fs->block_size;

    int rc = ext2_read_block(fs, blk, fs->scratch_block);
    if (rc < 0) { return rc; }

    memcpy(fs->scratch_block + off_in_blk, in, sizeof(struct ext2_inode_disk));
    return ext2_write_block(fs, blk, fs->scratch_block);
}

static uint32_t ext2_alloc_block(struct ext2_fs *fs)
{
    if (fs->sb.s_free_blocks_count == 0U) { return 0U; }

    for (uint32_t g = 0; g < fs->num_groups; g++) {
        if (fs->bgdt[g].bg_free_blocks_count == 0U) { continue; }

        if (ext2_read_block(fs, fs->bgdt[g].bg_block_bitmap, fs->scratch_bmp) < 0) {
            return 0U;
        }

        uint32_t group_start = fs->sb.s_first_data_block + g * fs->sb.s_blocks_per_group;
        uint32_t max_bits = fs->sb.s_blocks_per_group;
        if (group_start >= fs->sb.s_blocks_count) { continue; }
        if (max_bits > fs->sb.s_blocks_count - group_start) {
            max_bits = fs->sb.s_blocks_count - group_start;
        }

        for (uint32_t bit = 0; bit < max_bits; bit++) {
            if ((fs->scratch_bmp[bit >> 3] & (uint8_t)(1U << (bit & 7U))) == 0U) {
                uint32_t blk = group_start + bit;
                fs->scratch_bmp[bit >> 3] |= (uint8_t)(1U << (bit & 7U));

                if (ext2_write_block(fs, fs->bgdt[g].bg_block_bitmap, fs->scratch_bmp) < 0) {
                    return 0U;
                }

                fs->bgdt[g].bg_free_blocks_count--;
                fs->sb.s_free_blocks_count--;
                (void)ext2_flush_bgdt(fs);
                (void)ext2_flush_superblock(fs);

                /* Always zero newly allocated block on disk. */
                memset(fs->scratch_bmp, 0, fs->block_size);
                (void)ext2_write_block(fs, blk, fs->scratch_bmp);
                return blk;
            }
        }
    }
    return 0U;
}

static void ext2_free_block(struct ext2_fs *fs, uint32_t blk)
{
    if (blk < fs->sb.s_first_data_block || blk >= fs->sb.s_blocks_count) { return; }

    uint32_t rel = blk - fs->sb.s_first_data_block;
    uint32_t g = rel / fs->sb.s_blocks_per_group;
    uint32_t bit = rel % fs->sb.s_blocks_per_group;
    if (g >= fs->num_groups) { return; }

    if (ext2_read_block(fs, fs->bgdt[g].bg_block_bitmap, fs->scratch_bmp) < 0) {
        return;
    }

    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    if ((fs->scratch_bmp[bit >> 3] & mask) == 0U) { return; }

    fs->scratch_bmp[bit >> 3] &= (uint8_t)~mask;
    if (ext2_write_block(fs, fs->bgdt[g].bg_block_bitmap, fs->scratch_bmp) < 0) {
        return;
    }

    fs->bgdt[g].bg_free_blocks_count++;
    fs->sb.s_free_blocks_count++;
    (void)ext2_flush_bgdt(fs);
    (void)ext2_flush_superblock(fs);
}

static uint32_t ext2_alloc_inode(struct ext2_fs *fs, bool is_dir)
{
    if (fs->sb.s_free_inodes_count == 0U) { return 0U; }

    for (uint32_t g = 0; g < fs->num_groups; g++) {
        if (fs->bgdt[g].bg_free_inodes_count == 0U) { continue; }

        if (ext2_read_block(fs, fs->bgdt[g].bg_inode_bitmap, fs->scratch_bmp) < 0) {
            return 0U;
        }

        uint32_t start_bit = (g == 0U && fs->first_ino > 1U) ? (fs->first_ino - 1U) : 0U;
        for (uint32_t bit = start_bit; bit < fs->sb.s_inodes_per_group; bit++) {
            uint32_t ino = g * fs->sb.s_inodes_per_group + bit + 1U;
            if (ino > fs->sb.s_inodes_count) { break; }

            if ((fs->scratch_bmp[bit >> 3] & (uint8_t)(1U << (bit & 7U))) == 0U) {
                fs->scratch_bmp[bit >> 3] |= (uint8_t)(1U << (bit & 7U));
                if (ext2_write_block(fs, fs->bgdt[g].bg_inode_bitmap, fs->scratch_bmp) < 0) {
                    return 0U;
                }

                fs->bgdt[g].bg_free_inodes_count--;
                if (is_dir) { fs->bgdt[g].bg_used_dirs_count++; }
                fs->sb.s_free_inodes_count--;
                (void)ext2_flush_bgdt(fs);
                (void)ext2_flush_superblock(fs);
                return ino;
            }
        }
    }
    return 0U;
}

static void ext2_free_inode(struct ext2_fs *fs, uint32_t ino, bool is_dir)
{
    if (ino == 0U || ino > fs->sb.s_inodes_count) { return; }

    uint32_t g = (ino - 1U) / fs->sb.s_inodes_per_group;
    uint32_t bit = (ino - 1U) % fs->sb.s_inodes_per_group;
    if (g >= fs->num_groups) { return; }

    if (ext2_read_block(fs, fs->bgdt[g].bg_inode_bitmap, fs->scratch_bmp) < 0) {
        return;
    }

    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    if ((fs->scratch_bmp[bit >> 3] & mask) == 0U) { return; }

    fs->scratch_bmp[bit >> 3] &= (uint8_t)~mask;
    if (ext2_write_block(fs, fs->bgdt[g].bg_inode_bitmap, fs->scratch_bmp) < 0) {
        return;
    }

    fs->bgdt[g].bg_free_inodes_count++;
    if (is_dir && fs->bgdt[g].bg_used_dirs_count > 0U) {
        fs->bgdt[g].bg_used_dirs_count--;
    }
    fs->sb.s_free_inodes_count++;
    (void)ext2_flush_bgdt(fs);
    (void)ext2_flush_superblock(fs);
}

static uint32_t ext2_get_block_num(
    struct ext2_fs *fs,
    struct ext2_inode_disk *inode,
    uint32_t logical,
    bool create,
    bool *inode_dirty
)
{
    uint32_t ppb = fs->block_size / 4U;

    /* 1. Direct blocks (0..11) */
    if (logical < 12U) {
        if (inode->i_block[logical] == 0U && create) {
            uint32_t nb = ext2_alloc_block(fs);
            if (nb == 0U) { return 0U; }
            inode->i_block[logical] = nb;
            inode->i_blocks += fs->sectors_per_block;
            if (inode_dirty != NULL) { *inode_dirty = true; }
        }
        return inode->i_block[logical];
    }

    logical -= 12U;

    /* 2. Single indirect block (i_block[12]) */
    if (logical < ppb) {
        if (inode->i_block[12] == 0U) {
            if (!create) { return 0U; }
            uint32_t ind = ext2_alloc_block(fs);
            if (ind == 0U) { return 0U; }
            inode->i_block[12] = ind;
            inode->i_blocks += fs->sectors_per_block;
            if (inode_dirty != NULL) { *inode_dirty = true; }
        }

        if (ext2_read_block(fs, inode->i_block[12], fs->scratch_ind1) < 0) {
            return 0U;
        }
        uint32_t *ptrs = (uint32_t *)fs->scratch_ind1;
        if (ptrs[logical] == 0U && create) {
            uint32_t nb = ext2_alloc_block(fs);
            if (nb == 0U) { return 0U; }
            ptrs[logical] = nb;
            if (ext2_write_block(fs, inode->i_block[12], fs->scratch_ind1) < 0) {
                return 0U;
            }
            inode->i_blocks += fs->sectors_per_block;
            if (inode_dirty != NULL) { *inode_dirty = true; }
        }
        return ptrs[logical];
    }

    logical -= ppb;

    /* 3. Double indirect block (i_block[13]) */
    if (logical < ppb * ppb) {
        uint32_t idx1 = logical / ppb;
        uint32_t idx2 = logical % ppb;

        if (inode->i_block[13] == 0U) {
            if (!create) { return 0U; }
            uint32_t dind = ext2_alloc_block(fs);
            if (dind == 0U) { return 0U; }
            inode->i_block[13] = dind;
            inode->i_blocks += fs->sectors_per_block;
            if (inode_dirty != NULL) { *inode_dirty = true; }
        }

        if (ext2_read_block(fs, inode->i_block[13], fs->scratch_ind1) < 0) {
            return 0U;
        }
        uint32_t *l1 = (uint32_t *)fs->scratch_ind1;
        if (l1[idx1] == 0U) {
            if (!create) { return 0U; }
            uint32_t l2_blk = ext2_alloc_block(fs);
            if (l2_blk == 0U) { return 0U; }
            l1[idx1] = l2_blk;
            if (ext2_write_block(fs, inode->i_block[13], fs->scratch_ind1) < 0) {
                return 0U;
            }
            inode->i_blocks += fs->sectors_per_block;
            if (inode_dirty != NULL) { *inode_dirty = true; }
        }

        uint32_t l2_num = l1[idx1];
        if (ext2_read_block(fs, l2_num, fs->scratch_ind2) < 0) {
            return 0U;
        }
        uint32_t *l2 = (uint32_t *)fs->scratch_ind2;
        if (l2[idx2] == 0U && create) {
            uint32_t nb = ext2_alloc_block(fs);
            if (nb == 0U) { return 0U; }
            l2[idx2] = nb;
            if (ext2_write_block(fs, l2_num, fs->scratch_ind2) < 0) {
                return 0U;
            }
            inode->i_blocks += fs->sectors_per_block;
            if (inode_dirty != NULL) { *inode_dirty = true; }
        }
        return l2[idx2];
    }

    return 0U;
}

static void ext2_free_all_blocks(struct ext2_fs *fs, struct ext2_inode_disk *inode)
{
    uint32_t ppb = fs->block_size / 4U;

    for (uint32_t i = 0; i < 12U; i++) {
        if (inode->i_block[i] != 0U) {
            ext2_free_block(fs, inode->i_block[i]);
            inode->i_block[i] = 0U;
        }
    }

    if (inode->i_block[12] != 0U) {
        if (ext2_read_block(fs, inode->i_block[12], fs->scratch_ind1) == 0) {
            uint32_t *ptrs = (uint32_t *)fs->scratch_ind1;
            for (uint32_t i = 0; i < ppb; i++) {
                if (ptrs[i] != 0U) { ext2_free_block(fs, ptrs[i]); }
            }
        }
        ext2_free_block(fs, inode->i_block[12]);
        inode->i_block[12] = 0U;
    }

    if (inode->i_block[13] != 0U) {
        if (ext2_read_block(fs, inode->i_block[13], fs->scratch_ind1) == 0) {
            uint32_t *l1 = (uint32_t *)fs->scratch_ind1;
            for (uint32_t i = 0; i < ppb; i++) {
                if (l1[i] == 0U) { continue; }
                if (ext2_read_block(fs, l1[i], fs->scratch_ind2) == 0) {
                    uint32_t *l2 = (uint32_t *)fs->scratch_ind2;
                    for (uint32_t j = 0; j < ppb; j++) {
                        if (l2[j] != 0U) { ext2_free_block(fs, l2[j]); }
                    }
                }
                ext2_free_block(fs, l1[i]);
            }
        }
        ext2_free_block(fs, inode->i_block[13]);
        inode->i_block[13] = 0U;
    }

    inode->i_block[14] = 0U;
    inode->i_blocks = 0U;
    inode->i_size = 0U;
}

static struct vfs_node *ext2_find_cached_locked(struct ext2_fs *fs, uint32_t ino)
{
    for (size_t i = 0; i < EXT2_CACHE_SIZE; i++) {
        if (fs->cache[i] != NULL && fs->cache[i]->ino == (uint64_t)ino) {
            vfs_node_ref(fs->cache[i]);
            return fs->cache[i];
        }
    }
    return NULL;
}

static struct vfs_node *ext2_get_vnode_locked(struct ext2_fs *fs, uint32_t ino)
{
    struct vfs_node *cached = ext2_find_cached_locked(fs, ino);
    if (cached != NULL) { return cached; }

    struct ext2_inode_disk disk;
    if (ext2_read_inode(fs, ino, &disk) < 0) { return NULL; }

    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    if (node == NULL) { return NULL; }

    struct ext2_node_data *nd = (struct ext2_node_data *)kcalloc(1U, sizeof(struct ext2_node_data));
    if (nd == NULL) { kfree(node); return NULL; }

    nd->fs = fs;
    nd->ino = ino;

    uint16_t fmt = disk.i_mode & EXT2_S_IFMT;
    node->ino = (uint64_t)ino;
    node->type = (fmt == EXT2_S_IFDIR) ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    node->mode = (uint32_t)(disk.i_mode & 07777U);
    node->size = (uint64_t)disk.i_size;
    node->nlink = (uint32_t)disk.i_links_count;
    node->refcount = 1U;
    node->ops = &ext2_ops;
    node->fs_data = nd;

    for (size_t i = 0; i < EXT2_CACHE_SIZE; i++) {
        if (fs->cache[i] == NULL) {
            fs->cache[i] = node;
            break;
        }
    }
    return node;
}

static void ext2_release(struct vfs_node *node)
{
    if (node == NULL) { return; }
    struct ext2_node_data *nd = (struct ext2_node_data *)node->fs_data;
    if (nd != NULL && nd->fs != NULL) {
        struct ext2_fs *fs = nd->fs;
        uint64_t irq = spinlock_irq_save(&fs->lock);

        for (size_t i = 0; i < EXT2_CACHE_SIZE; i++) {
            if (fs->cache[i] == node) {
                fs->cache[i] = NULL;
                break;
            }
        }

        if (node->nlink == 0U) {
            struct ext2_inode_disk disk;
            if (ext2_read_inode(fs, nd->ino, &disk) == 0) {
                bool is_dir = ((disk.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
                ext2_free_all_blocks(fs, &disk);
                memset(&disk, 0, sizeof(disk));
                (void)ext2_write_inode(fs, nd->ino, &disk);
                ext2_free_inode(fs, nd->ino, is_dir);
            }
        }

        spinlock_irq_restore(&fs->lock, irq);
        kfree(nd);
    }
    kfree(node);
}

static int ext2_dir_find_locked(
    struct ext2_fs *fs,
    struct ext2_inode_disk *dir_inode,
    const char *name,
    uint32_t *ino_out
)
{
    size_t target_len = strlen(name);
    uint32_t num_blocks = (dir_inode->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys_blk = ext2_get_block_num(fs, dir_inode, b, false, NULL);
        if (phys_blk == 0U) { continue; }
        if (ext2_read_block(fs, phys_blk, fs->scratch_block) < 0) { return -EIO; }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            const struct ext2_dir_entry *de =
                (const struct ext2_dir_entry *)(fs->scratch_block + off);
            if (de->rec_len < 8U || off + de->rec_len > fs->block_size) { break; }
            if (de->inode != 0U && de->name_len == target_len &&
                memcmp(de->name, name, target_len) == 0) {
                if (ino_out != NULL) { *ino_out = de->inode; }
                return 0;
            }
            off += de->rec_len;
        }
    }
    return -ENOENT;
}

static int ext2_dir_add_entry_locked(
    struct ext2_fs *fs,
    uint32_t dir_ino,
    struct ext2_inode_disk *dir_inode,
    const char *name,
    uint32_t child_ino,
    uint8_t file_type
)
{
    size_t name_len = strlen(name);
    if (name_len == 0 || name_len > VFS_NAME_MAX) { return -EINVAL; }

    uint16_t needed = align4_u16((uint16_t)(8U + name_len));
    uint32_t num_blocks = (dir_inode->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys_blk = ext2_get_block_num(fs, dir_inode, b, false, NULL);
        if (phys_blk == 0U) { continue; }
        if (ext2_read_block(fs, phys_blk, fs->scratch_block) < 0) { return -EIO; }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            struct ext2_dir_entry *de = (struct ext2_dir_entry *)(fs->scratch_block + off);
            if (de->rec_len < 8U || off + de->rec_len > fs->block_size) { break; }

            if (de->inode == 0U && de->rec_len >= needed) {
                de->inode = child_ino;
                de->name_len = (uint8_t)name_len;
                de->file_type = file_type;
                memcpy(de->name, name, name_len);
                return ext2_write_block(fs, phys_blk, fs->scratch_block);
            }

            uint16_t actual = align4_u16((uint16_t)(8U + de->name_len));
            if (de->inode != 0U && de->rec_len >= actual + needed) {
                uint16_t leftover = (uint16_t)(de->rec_len - actual);
                de->rec_len = actual;

                struct ext2_dir_entry *fresh =
                    (struct ext2_dir_entry *)(fs->scratch_block + off + actual);
                fresh->inode = child_ino;
                fresh->rec_len = leftover;
                fresh->name_len = (uint8_t)name_len;
                fresh->file_type = file_type;
                memcpy(fresh->name, name, name_len);
                return ext2_write_block(fs, phys_blk, fs->scratch_block);
            }

            off += de->rec_len;
        }
    }

    /* No space in existing blocks: append a new directory block. */
    bool dirty = false;
    uint32_t new_blk = ext2_get_block_num(fs, dir_inode, num_blocks, true, &dirty);
    if (new_blk == 0U) { return -ENOSPC; }

    memset(fs->scratch_block, 0, fs->block_size);
    struct ext2_dir_entry *fresh = (struct ext2_dir_entry *)fs->scratch_block;
    fresh->inode = child_ino;
    fresh->rec_len = (uint16_t)fs->block_size;
    fresh->name_len = (uint8_t)name_len;
    fresh->file_type = file_type;
    memcpy(fresh->name, name, name_len);

    int rc = ext2_write_block(fs, new_blk, fs->scratch_block);
    if (rc < 0) { return rc; }

    dir_inode->i_size += fs->block_size;
    return ext2_write_inode(fs, dir_ino, dir_inode);
}

static int ext2_dir_remove_entry_locked(
    struct ext2_fs *fs,
    struct ext2_inode_disk *dir_inode,
    const char *name,
    uint32_t *removed_ino_out
)
{
    size_t target_len = strlen(name);
    uint32_t num_blocks = (dir_inode->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys_blk = ext2_get_block_num(fs, dir_inode, b, false, NULL);
        if (phys_blk == 0U) { continue; }
        if (ext2_read_block(fs, phys_blk, fs->scratch_block) < 0) { return -EIO; }

        uint32_t off = 0;
        struct ext2_dir_entry *prev = NULL;
        while (off + 8U <= fs->block_size) {
            struct ext2_dir_entry *de = (struct ext2_dir_entry *)(fs->scratch_block + off);
            if (de->rec_len < 8U || off + de->rec_len > fs->block_size) { break; }

            if (de->inode != 0U && de->name_len == target_len &&
                memcmp(de->name, name, target_len) == 0) {
                if (removed_ino_out != NULL) { *removed_ino_out = de->inode; }
                if (prev != NULL) {
                    prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
                } else {
                    de->inode = 0U;
                }
                return ext2_write_block(fs, phys_blk, fs->scratch_block);
            }

            prev = de;
            off += de->rec_len;
        }
    }
    return -ENOENT;
}


static int ext2_dir_replace_entry_locked(
    struct ext2_fs *fs,
    struct ext2_inode_disk *dir_inode,
    const char *name,
    uint32_t new_ino,
    uint8_t new_ft
)
{
    size_t target_len = strlen(name);
    uint32_t num_blocks = (dir_inode->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys_blk = ext2_get_block_num(fs, dir_inode, b, false, NULL);
        if (phys_blk == 0U) { continue; }
        if (ext2_read_block(fs, phys_blk, fs->scratch_block) < 0) { return -EIO; }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            struct ext2_dir_entry *de = (struct ext2_dir_entry *)(fs->scratch_block + off);
            if (de->rec_len < 8U || off + de->rec_len > fs->block_size) { break; }
            if (de->inode != 0U && de->name_len == target_len &&
                memcmp(de->name, name, target_len) == 0) {
                de->inode = new_ino;
                de->file_type = new_ft;
                return ext2_write_block(fs, phys_blk, fs->scratch_block);
            }
            off += de->rec_len;
        }
    }
    return -ENOENT;
}

static bool ext2_dir_is_empty_locked(struct ext2_fs *fs, struct ext2_inode_disk *dir_inode)
{
    uint32_t num_blocks = (dir_inode->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys_blk = ext2_get_block_num(fs, dir_inode, b, false, NULL);
        if (phys_blk == 0U) { continue; }
        if (ext2_read_block(fs, phys_blk, fs->scratch_block) < 0) { return false; }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            const struct ext2_dir_entry *de =
                (const struct ext2_dir_entry *)(fs->scratch_block + off);
            if (de->rec_len < 8U || off + de->rec_len > fs->block_size) { break; }
            if (de->inode != 0U) {
                bool is_dot = (de->name_len == 1U && de->name[0] == '.');
                bool is_dotdot = (de->name_len == 2U && de->name[0] == '.' && de->name[1] == '.');
                if (!is_dot && !is_dotdot) {
                    return false;
                }
            }
            off += de->rec_len;
        }
    }
    return true;
}

static int64_t ext2_read(struct vfs_node *node, uint64_t offset, void *buf, size_t count)
{
    if (node == NULL || node->type != VFS_TYPE_FILE) { return -EINVAL; }
    if (count == 0) { return 0; }

    struct ext2_node_data *nd = (struct ext2_node_data *)node->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk disk;
    int rc = ext2_read_inode(fs, nd->ino, &disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    if (offset >= disk.i_size) {
        spinlock_irq_restore(&fs->lock, irq);
        return 0;
    }

    uint64_t avail = (uint64_t)disk.i_size - offset;
    size_t to_read = (avail < (uint64_t)count) ? (size_t)avail : count;
    size_t done = 0;
    uint8_t *dst = (uint8_t *)buf;

    while (done < to_read) {
        uint64_t pos = offset + (uint64_t)done;
        uint32_t logical = (uint32_t)(pos / fs->block_size);
        uint32_t blk_off = (uint32_t)(pos % fs->block_size);
        size_t chunk = (size_t)(fs->block_size - blk_off);
        if (chunk > to_read - done) { chunk = to_read - done; }

        uint32_t phys_blk = ext2_get_block_num(fs, &disk, logical, false, NULL);
        if (phys_blk == 0U) {
            memset(dst + done, 0, chunk);
        } else {
            rc = ext2_read_block(fs, phys_blk, fs->scratch_block);
            if (rc < 0) {
                spinlock_irq_restore(&fs->lock, irq);
                return (done > 0U) ? (int64_t)done : rc;
            }
            memcpy(dst + done, fs->scratch_block + blk_off, chunk);
        }
        done += chunk;
    }

    spinlock_irq_restore(&fs->lock, irq);
    return (int64_t)done;
}

static int64_t ext2_write(struct vfs_node *node, uint64_t offset, const void *buf, size_t count)
{
    if (node == NULL || node->type != VFS_TYPE_FILE) { return -EINVAL; }
    if (count == 0) { return 0; }
    if (offset > 0x7FFFFFFFULL || count > (size_t)(0x7FFFFFFFULL - offset)) { return -EFBIG; }

    struct ext2_node_data *nd = (struct ext2_node_data *)node->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk disk;
    int rc = ext2_read_inode(fs, nd->ino, &disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;
    bool dirty = false;

    while (done < count) {
        uint64_t pos = offset + (uint64_t)done;
        uint32_t logical = (uint32_t)(pos / fs->block_size);
        uint32_t blk_off = (uint32_t)(pos % fs->block_size);
        size_t chunk = (size_t)(fs->block_size - blk_off);
        if (chunk > count - done) { chunk = count - done; }

        uint32_t phys_blk = ext2_get_block_num(fs, &disk, logical, true, &dirty);
        if (phys_blk == 0U) {
            rc = -ENOSPC;
            break;
        }

        if (blk_off != 0U || chunk < fs->block_size) {
            rc = ext2_read_block(fs, phys_blk, fs->scratch_block);
            if (rc < 0) { break; }
        }
        memcpy(fs->scratch_block + blk_off, src + done, chunk);
        rc = ext2_write_block(fs, phys_blk, fs->scratch_block);
        if (rc < 0) { break; }

        done += chunk;
    }

    if (offset + (uint64_t)done > (uint64_t)disk.i_size) {
        disk.i_size = (uint32_t)(offset + (uint64_t)done);
        node->size = (uint64_t)disk.i_size;
        dirty = true;
    }

    if (dirty) {
        (void)ext2_write_inode(fs, nd->ino, &disk);
    }

    spinlock_irq_restore(&fs->lock, irq);
    return (done > 0U) ? (int64_t)done : rc;
}

static void ext2_free_blocks_from(struct ext2_fs *fs, struct ext2_inode_disk *inode, uint32_t keep_blocks)
{
    uint32_t ppb = fs->block_size / 4U;

    for (uint32_t i = (keep_blocks < 12U) ? keep_blocks : 12U; i < 12U; i++) {
        if (inode->i_block[i] != 0U) {
            ext2_free_block(fs, inode->i_block[i]);
            inode->i_block[i] = 0U;
            if (inode->i_blocks >= fs->sectors_per_block) {
                inode->i_blocks -= fs->sectors_per_block;
            }
        }
    }

    if (inode->i_block[12] != 0U && keep_blocks < 12U + ppb) {
        uint32_t start_idx = (keep_blocks > 12U) ? (keep_blocks - 12U) : 0U;
        if (ext2_read_block(fs, inode->i_block[12], fs->scratch_ind1) == 0) {
            uint32_t *ptrs = (uint32_t *)fs->scratch_ind1;
            bool modified = false;
            bool any_left = false;
            for (uint32_t i = 0; i < ppb; i++) {
                if (i >= start_idx && ptrs[i] != 0U) {
                    ext2_free_block(fs, ptrs[i]);
                    ptrs[i] = 0U;
                    modified = true;
                    if (inode->i_blocks >= fs->sectors_per_block) {
                        inode->i_blocks -= fs->sectors_per_block;
                    }
                }
                if (ptrs[i] != 0U) { any_left = true; }
            }
            if (!any_left) {
                ext2_free_block(fs, inode->i_block[12]);
                inode->i_block[12] = 0U;
                if (inode->i_blocks >= fs->sectors_per_block) {
                    inode->i_blocks -= fs->sectors_per_block;
                }
            } else if (modified) {
                (void)ext2_write_block(fs, inode->i_block[12], fs->scratch_ind1);
            }
        }
    }

    uint32_t dind_base = 12U + ppb;
    if (inode->i_block[13] != 0U) {
        uint32_t rel_keep = (keep_blocks > dind_base) ? (keep_blocks - dind_base) : 0U;
        uint32_t start_l1 = rel_keep / ppb;
        uint32_t start_l2 = rel_keep % ppb;

        if (start_l1 < ppb && ext2_read_block(fs, inode->i_block[13], fs->scratch_ind1) == 0) {
            uint32_t *l1 = (uint32_t *)fs->scratch_ind1;
            bool l1_mod = false;
            bool l1_any = false;
            for (uint32_t i = 0; i < ppb; i++) {
                if (l1[i] == 0U) { continue; }
                if (i < start_l1) {
                    l1_any = true;
                    continue;
                }
                uint32_t j_start = (i == start_l1) ? start_l2 : 0U;
                if (ext2_read_block(fs, l1[i], fs->scratch_ind2) == 0) {
                    uint32_t *l2 = (uint32_t *)fs->scratch_ind2;
                    bool l2_mod = false;
                    bool l2_any = false;
                    for (uint32_t j = 0; j < ppb; j++) {
                        if (j >= j_start && l2[j] != 0U) {
                            ext2_free_block(fs, l2[j]);
                            l2[j] = 0U;
                            l2_mod = true;
                            if (inode->i_blocks >= fs->sectors_per_block) {
                                inode->i_blocks -= fs->sectors_per_block;
                            }
                        }
                        if (l2[j] != 0U) { l2_any = true; }
                    }
                    if (!l2_any) {
                        ext2_free_block(fs, l1[i]);
                        l1[i] = 0U;
                        l1_mod = true;
                        if (inode->i_blocks >= fs->sectors_per_block) {
                            inode->i_blocks -= fs->sectors_per_block;
                        }
                    } else {
                        if (l2_mod) {
                            (void)ext2_write_block(fs, l1[i], fs->scratch_ind2);
                        }
                        l1_any = true;
                    }
                } else {
                    l1_any = true;
                }
            }
            if (!l1_any) {
                ext2_free_block(fs, inode->i_block[13]);
                inode->i_block[13] = 0U;
                if (inode->i_blocks >= fs->sectors_per_block) {
                    inode->i_blocks -= fs->sectors_per_block;
                }
            } else if (l1_mod) {
                (void)ext2_write_block(fs, inode->i_block[13], fs->scratch_ind1);
            }
        }
    }
}

static int ext2_truncate(struct vfs_node *node, uint64_t new_size)
{
    if (node == NULL || node->type != VFS_TYPE_FILE) { return -EINVAL; }
    if (new_size > 0x7FFFFFFFULL) { return -EFBIG; }

    struct ext2_node_data *nd = (struct ext2_node_data *)node->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk disk;
    int rc = ext2_read_inode(fs, nd->ino, &disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    uint64_t old_size = (uint64_t)disk.i_size;
    if (new_size == old_size) {
        node->size = old_size;
        spinlock_irq_restore(&fs->lock, irq);
        return 0;
    }

    if (new_size == 0ULL) {
        ext2_free_all_blocks(fs, &disk);
        rc = ext2_write_inode(fs, nd->ino, &disk);
        if (rc == 0) { node->size = 0ULL; }
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }

    if (new_size < old_size) {
        uint32_t keep_blocks = (uint32_t)((new_size + fs->block_size - 1U) / fs->block_size);
        uint32_t tail_off = (uint32_t)(new_size % fs->block_size);
        if (tail_off != 0U && keep_blocks > 0U) {
            uint32_t last_blk = ext2_get_block_num(fs, &disk, keep_blocks - 1U, false, NULL);
            if (last_blk != 0U && ext2_read_block(fs, last_blk, fs->scratch_block) == 0) {
                memset(fs->scratch_block + tail_off, 0, fs->block_size - tail_off);
                (void)ext2_write_block(fs, last_blk, fs->scratch_block);
            }
        }
        ext2_free_blocks_from(fs, &disk, keep_blocks);
    } else {
        uint32_t old_tail = (uint32_t)(old_size % fs->block_size);
        if (old_tail != 0U) {
            uint32_t old_last_logical = (uint32_t)(old_size / fs->block_size);
            uint32_t last_blk = ext2_get_block_num(fs, &disk, old_last_logical, false, NULL);
            if (last_blk != 0U && ext2_read_block(fs, last_blk, fs->scratch_block) == 0) {
                memset(fs->scratch_block + old_tail, 0, fs->block_size - old_tail);
                (void)ext2_write_block(fs, last_blk, fs->scratch_block);
            }
        }
    }

    disk.i_size = (uint32_t)new_size;
    rc = ext2_write_inode(fs, nd->ino, &disk);
    if (rc == 0) { node->size = new_size; }

    spinlock_irq_restore(&fs->lock, irq);
    return rc;
}

static int ext2_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL || dir->type != VFS_TYPE_DIR) {
        return -EINVAL;
    }

    struct ext2_node_data *nd = (struct ext2_node_data *)dir->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk disk;
    int rc = ext2_read_inode(fs, nd->ino, &disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    uint32_t child_ino = 0U;
    rc = ext2_dir_find_locked(fs, &disk, name, &child_ino);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    struct vfs_node *child = ext2_get_vnode_locked(fs, child_ino);
    spinlock_irq_restore(&fs->lock, irq);
    if (child == NULL) { return -ENOMEM; }

    *out = child;
    return 0;
}

static int ext2_create(struct vfs_node *dir, const char *name, uint32_t mode, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }

    struct ext2_node_data *nd = (struct ext2_node_data *)dir->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk dir_disk;
    int rc = ext2_read_inode(fs, nd->ino, &dir_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    if (ext2_dir_find_locked(fs, &dir_disk, name, NULL) == 0) {
        spinlock_irq_restore(&fs->lock, irq);
        return -EEXIST;
    }

    uint32_t new_ino = ext2_alloc_inode(fs, false);
    if (new_ino == 0U) { spinlock_irq_restore(&fs->lock, irq); return -ENOSPC; }

    struct ext2_inode_disk child_disk;
    memset(&child_disk, 0, sizeof(child_disk));
    child_disk.i_mode = (uint16_t)(EXT2_S_IFREG | (mode & 0777U));
    child_disk.i_links_count = 1U;
    rc = ext2_write_inode(fs, new_ino, &child_disk);
    if (rc < 0) {
        ext2_free_inode(fs, new_ino, false);
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }

    rc = ext2_dir_add_entry_locked(fs, nd->ino, &dir_disk, name, new_ino, EXT2_FT_REG_FILE);
    if (rc < 0) {
        ext2_free_inode(fs, new_ino, false);
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }
    dir->size = (uint64_t)dir_disk.i_size;

    struct vfs_node *child = ext2_get_vnode_locked(fs, new_ino);
    spinlock_irq_restore(&fs->lock, irq);
    if (child == NULL) { return -ENOMEM; }

    if (out != NULL) { *out = child; }
    else { vfs_node_unref(child); }
    return 0;
}

static int ext2_mkdir(struct vfs_node *dir, const char *name, uint32_t mode, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }

    struct ext2_node_data *nd = (struct ext2_node_data *)dir->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk dir_disk;
    int rc = ext2_read_inode(fs, nd->ino, &dir_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    if (ext2_dir_find_locked(fs, &dir_disk, name, NULL) == 0) {
        spinlock_irq_restore(&fs->lock, irq);
        return -EEXIST;
    }

    uint32_t new_ino = ext2_alloc_inode(fs, true);
    if (new_ino == 0U) { spinlock_irq_restore(&fs->lock, irq); return -ENOSPC; }

    uint32_t dir_blk = ext2_alloc_block(fs);
    if (dir_blk == 0U) {
        ext2_free_inode(fs, new_ino, true);
        spinlock_irq_restore(&fs->lock, irq);
        return -ENOSPC;
    }

    /* Populate "." and ".." in the new directory block. */
    memset(fs->scratch_block, 0, fs->block_size);
    struct ext2_dir_entry *dot = (struct ext2_dir_entry *)fs->scratch_block;
    dot->inode = new_ino;
    dot->rec_len = 12U;
    dot->name_len = 1U;
    dot->file_type = EXT2_FT_DIR;
    dot->name[0] = '.';

    struct ext2_dir_entry *dotdot = (struct ext2_dir_entry *)(fs->scratch_block + 12U);
    dotdot->inode = nd->ino;
    dotdot->rec_len = (uint16_t)(fs->block_size - 12U);
    dotdot->name_len = 2U;
    dotdot->file_type = EXT2_FT_DIR;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';

    rc = ext2_write_block(fs, dir_blk, fs->scratch_block);
    if (rc < 0) {
        ext2_free_block(fs, dir_blk);
        ext2_free_inode(fs, new_ino, true);
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }

    struct ext2_inode_disk child_disk;
    memset(&child_disk, 0, sizeof(child_disk));
    child_disk.i_mode = (uint16_t)(EXT2_S_IFDIR | (mode & 0777U));
    child_disk.i_size = fs->block_size;
    child_disk.i_links_count = 2U;
    child_disk.i_blocks = fs->sectors_per_block;
    child_disk.i_block[0] = dir_blk;

    rc = ext2_write_inode(fs, new_ino, &child_disk);
    if (rc < 0) {
        ext2_free_block(fs, dir_blk);
        ext2_free_inode(fs, new_ino, true);
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }

    rc = ext2_dir_add_entry_locked(fs, nd->ino, &dir_disk, name, new_ino, EXT2_FT_DIR);
    if (rc < 0) {
        ext2_free_block(fs, dir_blk);
        ext2_free_inode(fs, new_ino, true);
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }

    dir_disk.i_links_count++;
    (void)ext2_write_inode(fs, nd->ino, &dir_disk);
    dir->nlink = (uint32_t)dir_disk.i_links_count;
    dir->size = (uint64_t)dir_disk.i_size;

    struct vfs_node *child = ext2_get_vnode_locked(fs, new_ino);
    spinlock_irq_restore(&fs->lock, irq);
    if (child == NULL) { return -ENOMEM; }

    if (out != NULL) { *out = child; }
    else { vfs_node_unref(child); }
    return 0;
}

static int ext2_link(struct vfs_node *dir, const char *name, struct vfs_node *target)
{
    if (dir == NULL || name == NULL || target == NULL ||
        dir->type != VFS_TYPE_DIR || target->type != VFS_TYPE_FILE) {
        return -EINVAL;
    }

    struct ext2_node_data *dnd = (struct ext2_node_data *)dir->fs_data;
    struct ext2_node_data *tnd = (struct ext2_node_data *)target->fs_data;
    if (dnd == NULL || tnd == NULL || dnd->fs != tnd->fs) { return -EXDEV; }

    struct ext2_fs *fs = dnd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk dir_disk;
    int rc = ext2_read_inode(fs, dnd->ino, &dir_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    if (ext2_dir_find_locked(fs, &dir_disk, name, NULL) == 0) {
        spinlock_irq_restore(&fs->lock, irq);
        return -EEXIST;
    }

    struct ext2_inode_disk tgt_disk;
    rc = ext2_read_inode(fs, tnd->ino, &tgt_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    rc = ext2_dir_add_entry_locked(fs, dnd->ino, &dir_disk, name, tnd->ino, EXT2_FT_REG_FILE);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    tgt_disk.i_links_count++;
    rc = ext2_write_inode(fs, tnd->ino, &tgt_disk);
    if (rc == 0) {
        target->nlink = (uint32_t)tgt_disk.i_links_count;
        dir->size = (uint64_t)dir_disk.i_size;
    }

    spinlock_irq_restore(&fs->lock, irq);
    return rc;
}

static int ext2_unlink(struct vfs_node *dir, const char *name)
{
    if (dir == NULL || name == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) { return -EISDIR; }

    struct ext2_node_data *nd = (struct ext2_node_data *)dir->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk dir_disk;
    int rc = ext2_read_inode(fs, nd->ino, &dir_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    uint32_t target_ino = 0U;
    rc = ext2_dir_find_locked(fs, &dir_disk, name, &target_ino);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    struct ext2_inode_disk tgt_disk;
    rc = ext2_read_inode(fs, target_ino, &tgt_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    if ((tgt_disk.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) {
        spinlock_irq_restore(&fs->lock, irq);
        return -EISDIR;
    }

    rc = ext2_dir_remove_entry_locked(fs, &dir_disk, name, NULL);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    if (tgt_disk.i_links_count > 0U) { tgt_disk.i_links_count--; }

    struct vfs_node *cached = ext2_find_cached_locked(fs, target_ino);
    if (cached != NULL) {
        cached->nlink = (uint32_t)tgt_disk.i_links_count;
        (void)ext2_write_inode(fs, target_ino, &tgt_disk);
        spinlock_irq_restore(&fs->lock, irq);
        /* If this was the sole ref and nlink==0, ext2_release frees disk blocks+inode. */
        vfs_node_unref(cached);
        return 0;
    }

    if (tgt_disk.i_links_count == 0U) {
        ext2_free_all_blocks(fs, &tgt_disk);
        memset(&tgt_disk, 0, sizeof(tgt_disk));
        (void)ext2_write_inode(fs, target_ino, &tgt_disk);
        ext2_free_inode(fs, target_ino, false);
    } else {
        (void)ext2_write_inode(fs, target_ino, &tgt_disk);
    }

    spinlock_irq_restore(&fs->lock, irq);
    return 0;
}

static int ext2_rmdir(struct vfs_node *dir, const char *name)
{
    if (dir == NULL || name == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) { return -EINVAL; }

    struct ext2_node_data *nd = (struct ext2_node_data *)dir->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk dir_disk;
    int rc = ext2_read_inode(fs, nd->ino, &dir_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    uint32_t target_ino = 0U;
    rc = ext2_dir_find_locked(fs, &dir_disk, name, &target_ino);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }
    if (target_ino == EXT2_ROOT_INO) {
        spinlock_irq_restore(&fs->lock, irq);
        return -EBUSY;
    }

    struct ext2_inode_disk tgt_disk;
    rc = ext2_read_inode(fs, target_ino, &tgt_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }
    if ((tgt_disk.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        spinlock_irq_restore(&fs->lock, irq);
        return -ENOTDIR;
    }
    if (!ext2_dir_is_empty_locked(fs, &tgt_disk)) {
        spinlock_irq_restore(&fs->lock, irq);
        return -ENOTEMPTY;
    }

    rc = ext2_dir_remove_entry_locked(fs, &dir_disk, name, NULL);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    if (dir_disk.i_links_count > 2U) { dir_disk.i_links_count--; }
    (void)ext2_write_inode(fs, nd->ino, &dir_disk);
    dir->nlink = (uint32_t)dir_disk.i_links_count;

    tgt_disk.i_links_count = 0U;
    struct vfs_node *cached = ext2_find_cached_locked(fs, target_ino);
    if (cached != NULL) {
        cached->nlink = 0U;
        (void)ext2_write_inode(fs, target_ino, &tgt_disk);
        spinlock_irq_restore(&fs->lock, irq);
        vfs_node_unref(cached);
        return 0;
    }

    ext2_free_all_blocks(fs, &tgt_disk);
    memset(&tgt_disk, 0, sizeof(tgt_disk));
    (void)ext2_write_inode(fs, target_ino, &tgt_disk);
    ext2_free_inode(fs, target_ino, true);

    spinlock_irq_restore(&fs->lock, irq);
    return 0;
}


static int ext2_rename(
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

    struct ext2_node_data *old_nd = (struct ext2_node_data *)old_dir->fs_data;
    struct ext2_node_data *new_nd = (struct ext2_node_data *)new_dir->fs_data;
    if (old_nd == NULL || new_nd == NULL || old_nd->fs != new_nd->fs) {
        return -EXDEV;
    }

    struct ext2_fs *fs = old_nd->fs;
    bool same_dir = (old_nd->ino == new_nd->ino);
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk old_dir_disk;
    int rc = ext2_read_inode(fs, old_nd->ino, &old_dir_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    uint32_t src_ino = 0U;
    rc = ext2_dir_find_locked(fs, &old_dir_disk, old_name, &src_ino);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }
    if (src_ino == EXT2_ROOT_INO) {
        spinlock_irq_restore(&fs->lock, irq);
        return -EBUSY;
    }

    struct ext2_inode_disk src_disk;
    rc = ext2_read_inode(fs, src_ino, &src_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }
    bool src_is_dir = ((src_disk.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    uint8_t src_ft = src_is_dir ? EXT2_FT_DIR : EXT2_FT_REG_FILE;

    struct ext2_inode_disk new_dir_disk;
    if (same_dir) {
        new_dir_disk = old_dir_disk;
    } else {
        rc = ext2_read_inode(fs, new_nd->ino, &new_dir_disk);
        if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }
    }

    uint32_t dst_ino = 0U;
    bool dst_exists = (ext2_dir_find_locked(fs, &new_dir_disk, new_name, &dst_ino) == 0);
    struct ext2_inode_disk dst_disk;
    bool dst_is_dir = false;

    if (dst_exists) {
        if (dst_ino == src_ino) {
            spinlock_irq_restore(&fs->lock, irq);
            return 0;
        }
        if (dst_ino == EXT2_ROOT_INO) {
            spinlock_irq_restore(&fs->lock, irq);
            return -EBUSY;
        }
        rc = ext2_read_inode(fs, dst_ino, &dst_disk);
        if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }
        dst_is_dir = ((dst_disk.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);

        if (src_is_dir && !dst_is_dir) {
            spinlock_irq_restore(&fs->lock, irq);
            return -ENOTDIR;
        }
        if (!src_is_dir && dst_is_dir) {
            spinlock_irq_restore(&fs->lock, irq);
            return -EISDIR;
        }
        if (dst_is_dir && !ext2_dir_is_empty_locked(fs, &dst_disk)) {
            spinlock_irq_restore(&fs->lock, irq);
            return -ENOTEMPTY;
        }
    }

    if (dst_exists) {
        rc = ext2_dir_replace_entry_locked(fs, &new_dir_disk, new_name, src_ino, src_ft);
    } else {
        rc = ext2_dir_add_entry_locked(fs, new_nd->ino, &new_dir_disk, new_name, src_ino, src_ft);
    }
    if (rc < 0) {
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }

    if (same_dir) {
        old_dir_disk = new_dir_disk;
    }

    rc = ext2_dir_remove_entry_locked(fs, &old_dir_disk, old_name, NULL);
    if (rc < 0) {
        spinlock_irq_restore(&fs->lock, irq);
        return rc;
    }

    if (src_is_dir && !same_dir) {
        (void)ext2_dir_replace_entry_locked(fs, &src_disk, "..", new_nd->ino, EXT2_FT_DIR);
        if (old_dir_disk.i_links_count > 2U) { old_dir_disk.i_links_count--; }
        (void)ext2_write_inode(fs, old_nd->ino, &old_dir_disk);
        old_dir->nlink = (uint32_t)old_dir_disk.i_links_count;

        if (!dst_exists) {
            new_dir_disk.i_links_count++;
            (void)ext2_write_inode(fs, new_nd->ino, &new_dir_disk);
            new_dir->nlink = (uint32_t)new_dir_disk.i_links_count;
        }
    } else if (src_is_dir && same_dir && dst_exists) {
        if (old_dir_disk.i_links_count > 2U) { old_dir_disk.i_links_count--; }
        (void)ext2_write_inode(fs, old_nd->ino, &old_dir_disk);
        old_dir->nlink = (uint32_t)old_dir_disk.i_links_count;
        new_dir_disk = old_dir_disk;
    }

    old_dir->size = (uint64_t)old_dir_disk.i_size;
    new_dir->size = (uint64_t)new_dir_disk.i_size;

    struct vfs_node *cached_dst = NULL;
    if (dst_exists) {
        if (dst_is_dir) {
            dst_disk.i_links_count = 0U;
        } else if (dst_disk.i_links_count > 0U) {
            dst_disk.i_links_count--;
        }

        cached_dst = ext2_find_cached_locked(fs, dst_ino);
        if (cached_dst != NULL) {
            cached_dst->nlink = (uint32_t)dst_disk.i_links_count;
            (void)ext2_write_inode(fs, dst_ino, &dst_disk);
        } else if (dst_disk.i_links_count == 0U) {
            ext2_free_all_blocks(fs, &dst_disk);
            memset(&dst_disk, 0, sizeof(dst_disk));
            (void)ext2_write_inode(fs, dst_ino, &dst_disk);
            ext2_free_inode(fs, dst_ino, dst_is_dir);
        } else {
            (void)ext2_write_inode(fs, dst_ino, &dst_disk);
        }
    }

    spinlock_irq_restore(&fs->lock, irq);
    if (cached_dst != NULL) {
        vfs_node_unref(cached_dst);
    }
    return 0;
}

static int ext2_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }

    struct ext2_node_data *nd = (struct ext2_node_data *)dir->fs_data;
    struct ext2_fs *fs = nd->fs;
    uint64_t irq = spinlock_irq_save(&fs->lock);

    struct ext2_inode_disk dir_disk;
    int rc = ext2_read_inode(fs, nd->ino, &dir_disk);
    if (rc < 0) { spinlock_irq_restore(&fs->lock, irq); return rc; }

    size_t seen = 0;
    uint32_t num_blocks = (dir_disk.i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys_blk = ext2_get_block_num(fs, &dir_disk, b, false, NULL);
        if (phys_blk == 0U) { continue; }
        if (ext2_read_block(fs, phys_blk, fs->scratch_block) < 0) {
            spinlock_irq_restore(&fs->lock, irq);
            return -EIO;
        }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            const struct ext2_dir_entry *de =
                (const struct ext2_dir_entry *)(fs->scratch_block + off);
            if (de->rec_len < 8U || off + de->rec_len > fs->block_size) { break; }

            if (de->inode != 0U) {
                if (seen == index) {
                    uint32_t child_ino = de->inode;
                    size_t copy_len = de->name_len;
                    if (copy_len > VFS_NAME_MAX) { copy_len = VFS_NAME_MAX; }
                    memcpy(out->name, de->name, copy_len);
                    out->name[copy_len] = '\0';

                    struct ext2_inode_disk child_disk;
                    if (ext2_read_inode(fs, child_ino, &child_disk) == 0) {
                        uint16_t fmt = child_disk.i_mode & EXT2_S_IFMT;
                        out->ino = (uint64_t)child_ino;
                        out->type = (fmt == EXT2_S_IFDIR) ? VFS_TYPE_DIR : VFS_TYPE_FILE;
                        out->mode = (uint32_t)(child_disk.i_mode & 07777U);
                        out->size = (uint64_t)child_disk.i_size;
                    } else {
                        out->ino = (uint64_t)child_ino;
                        out->type = (de->file_type == EXT2_FT_DIR) ? VFS_TYPE_DIR : VFS_TYPE_FILE;
                        out->mode = 0644U;
                        out->size = 0ULL;
                    }
                    spinlock_irq_restore(&fs->lock, irq);
                    return 0;
                }
                seen++;
            }
            off += de->rec_len;
        }
    }

    spinlock_irq_restore(&fs->lock, irq);
    return -ENOENT;
}

static const struct vfs_ops ext2_ops = {
    .read = ext2_read,
    .write = ext2_write,
    .truncate = ext2_truncate,
    .lookup = ext2_lookup,
    .create = ext2_create,
    .mkdir = ext2_mkdir,
    .link = ext2_link,
    .unlink = ext2_unlink,
    .rmdir = ext2_rmdir,
    .rename = ext2_rename,
    .readdir = ext2_readdir,
    .release = ext2_release
};

struct vfs_node *ext2_mount(struct blkdev *dev)
{
    if (dev == NULL || dev->sector_size != 512U || dev->sector_count < 16ULL) {
        return NULL;
    }

    struct ext2_fs *fs = (struct ext2_fs *)kcalloc(1U, sizeof(struct ext2_fs));
    if (fs == NULL) { return NULL; }

    spinlock_init(&fs->lock);
    fs->dev = dev;

    if (blkdev_read(dev, 2ULL, 2U, &fs->sb) < 0) {
        kfree(fs);
        return NULL;
    }

    if (fs->sb.s_magic != EXT2_SUPER_MAGIC || fs->sb.s_log_block_size > 2U ||
        fs->sb.s_blocks_per_group == 0U || fs->sb.s_inodes_per_group == 0U) {
        kfree(fs);
        return NULL;
    }
    /* Reject ext3/ext4 volumes (journal, extents, 64bit, flex_bg, meta_bg, etc.)
     * so EagleOS only mounts pure ext2 volumes and never touches host ext4 partitions. */
    if (fs->sb.s_rev_level >= 1U) {
        if ((fs->sb.s_feature_compat & 0x0004U) != 0U ||       /* HAS_JOURNAL (ext3/4) */
            (fs->sb.s_feature_incompat & ~0x0002U) != 0U) {    /* anything beyond FILETYPE */
            kfree(fs);
            return NULL;
        }
    }

    fs->block_size = 1024U << fs->sb.s_log_block_size;
    fs->sectors_per_block = fs->block_size / 512U;
    fs->inode_size = (fs->sb.s_rev_level >= 1U && fs->sb.s_inode_size >= 128U)
                         ? fs->sb.s_inode_size : 128U;
    fs->first_ino = (fs->sb.s_rev_level >= 1U && fs->sb.s_first_ino >= 11U)
                        ? fs->sb.s_first_ino : 11U;
    fs->bgdt_block = fs->sb.s_first_data_block + 1U;
    fs->num_groups = (fs->sb.s_blocks_count + fs->sb.s_blocks_per_group - 1U) /
                     fs->sb.s_blocks_per_group;

    uint32_t bgdt_bytes = fs->num_groups * (uint32_t)sizeof(struct ext2_group_desc);
    fs->bgdt_blocks = (bgdt_bytes + fs->block_size - 1U) / fs->block_size;
    fs->bgdt = (struct ext2_group_desc *)kmalloc((size_t)fs->bgdt_blocks * fs->block_size);
    fs->scratch_block = (uint8_t *)kmalloc(fs->block_size);
    fs->scratch_ind1 = (uint8_t *)kmalloc(fs->block_size);
    fs->scratch_ind2 = (uint8_t *)kmalloc(fs->block_size);
    fs->scratch_bmp = (uint8_t *)kmalloc(fs->block_size);

    if (fs->bgdt == NULL || fs->scratch_block == NULL ||
        fs->scratch_ind1 == NULL || fs->scratch_ind2 == NULL || fs->scratch_bmp == NULL) {
        if (fs->bgdt != NULL) { kfree(fs->bgdt); }
        if (fs->scratch_block != NULL) { kfree(fs->scratch_block); }
        if (fs->scratch_ind1 != NULL) { kfree(fs->scratch_ind1); }
        if (fs->scratch_ind2 != NULL) { kfree(fs->scratch_ind2); }
        if (fs->scratch_bmp != NULL) { kfree(fs->scratch_bmp); }
        kfree(fs);
        return NULL;
    }

    uint8_t *dst = (uint8_t *)fs->bgdt;
    for (uint32_t i = 0; i < fs->bgdt_blocks; i++) {
        if (ext2_read_block(fs, fs->bgdt_block + i, dst + (size_t)i * fs->block_size) < 0) {
            kfree(fs->bgdt);
            kfree(fs->scratch_block);
            kfree(fs->scratch_ind1);
            kfree(fs->scratch_ind2);
            kfree(fs->scratch_bmp);
            kfree(fs);
            return NULL;
        }
    }

    uint64_t irq = spinlock_irq_save(&fs->lock);
    struct vfs_node *root = ext2_get_vnode_locked(fs, EXT2_ROOT_INO);
    spinlock_irq_restore(&fs->lock, irq);

    if (root == NULL) {
        kfree(fs->bgdt);
        kfree(fs->scratch_block);
        kfree(fs->scratch_ind1);
        kfree(fs->scratch_ind2);
        kfree(fs->scratch_bmp);
        kfree(fs);
        return NULL;
    }

    return root;
}
