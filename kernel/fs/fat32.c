/*
 * EagleOS v0.14.0 Read/Write FAT32 Filesystem Driver (with VFAT LFN support)
 * Supports:
 *   - BPB + FSInfo parsing & validation
 *   - Reading & writing both 8.3 short names (with NT case flags) and VFAT Long File Names
 *   - Case-insensitive lookup, directory expansion, cluster allocation/freeing across all FAT copies
 *   - Full POSIX VFS ops: read, write, truncate, lookup, create, mkdir, unlink, rmdir, rename, readdir
 *   - Interrupt-friendly atomic locking so USB I/O never stalls IRQ handlers
 */
#include <eagleos/fat32.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/sched.h>
#include <eagleos/string.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FAT32_ATTR_RO        0x01U
#define FAT32_ATTR_HIDDEN    0x02U
#define FAT32_ATTR_SYSTEM    0x04U
#define FAT32_ATTR_VOLUME_ID 0x08U
#define FAT32_ATTR_DIRECTORY 0x10U
#define FAT32_ATTR_ARCHIVE   0x20U
#define FAT32_ATTR_LFN       0x0FU

#define FAT32_EOC_MIN        0x0FFFFFF8U
#define FAT32_EOC_MARK       0x0FFFFFFFU
#define FAT32_BAD_CLUSTER    0x0FFFFFF7U
#define FAT32_MASK           0x0FFFFFFFU

#define FAT32_CACHE_SIZE     64U
#define FAT32_MAX_CHAIN      65536U

struct fat32_bpb {
    uint8_t  jmp[3];
    uint8_t  oem[8];
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  num_fats;
    uint16_t root_entry_count;
    uint16_t total_sectors_16;
    uint8_t  media;
    uint16_t fat_size_16;
    uint16_t sectors_per_track;
    uint16_t num_heads;
    uint32_t hidden_sectors;
    uint32_t total_sectors_32;
    /* FAT32 extended BPB */
    uint32_t fat_size_32;
    uint16_t ext_flags;
    uint16_t fs_version;
    uint32_t root_cluster;
    uint16_t fs_info_sector;
    uint16_t backup_boot_sector;
    uint8_t  reserved[12];
    uint8_t  drive_number;
    uint8_t  reserved1;
    uint8_t  boot_sig;
    uint32_t volume_id;
    char     volume_label[11];
    char     fs_type[8];
} __attribute__((packed));

struct fat32_dirent_disk {
    uint8_t  name[11];
    uint8_t  attr;
    uint8_t  ntres;
    uint8_t  crt_time_tenth;
    uint16_t crt_time;
    uint16_t crt_date;
    uint16_t lst_acc_date;
    uint16_t fst_clus_hi;
    uint16_t wrt_time;
    uint16_t wrt_date;
    uint16_t fst_clus_lo;
    uint32_t file_size;
} __attribute__((packed));

struct fat32_lfn_disk {
    uint8_t  ord;
    uint16_t name1[5];
    uint8_t  attr;
    uint8_t  type;
    uint8_t  chksum;
    uint16_t name2[6];
    uint16_t fst_clus_lo;
    uint16_t name3[2];
} __attribute__((packed));

_Static_assert(sizeof(struct fat32_dirent_disk) == 32U, "FAT32 dirent must be 32 bytes");
_Static_assert(sizeof(struct fat32_lfn_disk) == 32U, "FAT32 LFN dirent must be 32 bytes");

struct fat32_fs {
    struct blkdev *dev;
    volatile uint32_t busy;
    uint32_t sectors_per_cluster;
    uint32_t cluster_size;
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t fat_size_sectors;
    uint32_t data_start_lba;
    uint32_t root_cluster;
    uint32_t total_clusters;
    uint32_t fs_info_sector;
    uint32_t alloc_hint;
    uint8_t *cluster_buf;
    uint8_t  fat_sector_buf[512];
    uint64_t fat_sector_lba;
    bool     fat_sector_valid;
    struct vfs_node *cache[FAT32_CACHE_SIZE];
};

struct fat32_node_data {
    struct fat32_fs *fs;
    bool     is_root;
    uint32_t first_cluster;
    /* Location of this node's 8.3 directory entry on disk (for metadata updates) */
    uint32_t parent_cluster;
    uint32_t entry_index;    /* 32-byte slot index of 8.3 entry within parent dir */
    uint32_t lfn_start;      /* first slot index of LFN chain (== entry_index if no LFN) */
    uint8_t  attr;
    /* Sequential cluster-walk cache */
    uint32_t cached_idx;
    uint32_t cached_cluster;
};

struct fat32_found_entry {
    uint32_t lfn_start;
    uint32_t entry_index;
    struct fat32_dirent_disk raw;
    char     name[VFS_NAME_MAX + 1U];
};

static const struct vfs_ops fat32_ops;

static void fat32_lock(struct fat32_fs *fs)
{
    while (__atomic_exchange_n(&fs->busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
}

static void fat32_unlock(struct fat32_fs *fs)
{
    __atomic_store_n(&fs->busy, 0U, __ATOMIC_RELEASE);
}

static bool is_pow2_u8(uint8_t v)
{
    return v != 0U && (v & (uint8_t)(v - 1U)) == 0U;
}

static char to_upper_ascii(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

static char to_lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool fat32_name_eq(const char *a, const char *b)
{
    while (*a != '\0' || *b != '\0') {
        if (to_upper_ascii(*a) != to_upper_ascii(*b)) { return false; }
        a++; b++;
    }
    return true;
}

static uint32_t dirent_first_cluster(const struct fat32_dirent_disk *de)
{
    return (((uint32_t)de->fst_clus_hi << 16) | (uint32_t)de->fst_clus_lo) & FAT32_MASK;
}

static void dirent_set_first_cluster(struct fat32_dirent_disk *de, uint32_t clus)
{
    clus &= FAT32_MASK;
    de->fst_clus_hi = (uint16_t)(clus >> 16);
    de->fst_clus_lo = (uint16_t)(clus & 0xFFFFU);
}

static uint64_t fat32_make_ino(uint32_t parent_clus, uint32_t entry_idx, bool is_root)
{
    if (is_root) { return 2ULL; }
    return ((uint64_t)parent_clus << 20) | ((uint64_t)entry_idx + 16ULL);
}

static uint64_t cluster_to_lba(const struct fat32_fs *fs, uint32_t cluster)
{
    return (uint64_t)fs->data_start_lba +
           (uint64_t)(cluster - 2U) * (uint64_t)fs->sectors_per_cluster;
}

static int fat32_read_cluster(struct fat32_fs *fs, uint32_t cluster, void *buf)
{
    if (cluster < 2U || cluster >= fs->total_clusters + 2U) { return -EIO; }
    return blkdev_read(fs->dev, cluster_to_lba(fs, cluster), fs->sectors_per_cluster, buf);
}

static int fat32_write_cluster(struct fat32_fs *fs, uint32_t cluster, const void *buf)
{
    if (cluster < 2U || cluster >= fs->total_clusters + 2U) { return -EIO; }
    return blkdev_write(fs->dev, cluster_to_lba(fs, cluster), fs->sectors_per_cluster, buf);
}

/* ---- FAT Table Access ---- */
static int fat32_load_fat_sector(struct fat32_fs *fs, uint64_t sec_lba)
{
    if (fs->fat_sector_valid && fs->fat_sector_lba == sec_lba) {
        return 0;
    }
    int rc = blkdev_read(fs->dev, sec_lba, 1U, fs->fat_sector_buf);
    if (rc < 0) {
        fs->fat_sector_valid = false;
        return rc;
    }
    fs->fat_sector_lba = sec_lba;
    fs->fat_sector_valid = true;
    return 0;
}

static int fat32_fat_get(struct fat32_fs *fs, uint32_t cluster, uint32_t *val_out)
{
    if (cluster < 2U || cluster >= fs->total_clusters + 2U) { return -EINVAL; }
    uint64_t fat_off = (uint64_t)cluster * 4ULL;
    uint64_t sec_off = fat_off / 512ULL;
    size_t   ent_off = (size_t)(fat_off % 512ULL);
    if (sec_off >= fs->fat_size_sectors) { return -EINVAL; }

    int rc = fat32_load_fat_sector(fs, (uint64_t)fs->reserved_sectors + sec_off);
    if (rc < 0) { return rc; }

    uint32_t raw = 0U;
    memcpy(&raw, fs->fat_sector_buf + ent_off, 4U);
    *val_out = raw & FAT32_MASK;
    return 0;
}

static int fat32_fat_set(struct fat32_fs *fs, uint32_t cluster, uint32_t val)
{
    if (cluster < 2U || cluster >= fs->total_clusters + 2U) { return -EINVAL; }
    uint64_t fat_off = (uint64_t)cluster * 4ULL;
    uint64_t sec_off = fat_off / 512ULL;
    size_t   ent_off = (size_t)(fat_off % 512ULL);
    if (sec_off >= fs->fat_size_sectors) { return -EINVAL; }

    uint64_t fat0_lba = (uint64_t)fs->reserved_sectors + sec_off;
    int rc = fat32_load_fat_sector(fs, fat0_lba);
    if (rc < 0) { return rc; }

    uint32_t old = 0U;
    memcpy(&old, fs->fat_sector_buf + ent_off, 4U);
    uint32_t updated = (old & 0xF0000000U) | (val & FAT32_MASK);
    memcpy(fs->fat_sector_buf + ent_off, &updated, 4U);

    for (uint32_t f = 0U; f < fs->num_fats; f++) {
        uint64_t lba = (uint64_t)fs->reserved_sectors + (uint64_t)f * (uint64_t)fs->fat_size_sectors + sec_off;
        rc = blkdev_write(fs->dev, lba, 1U, fs->fat_sector_buf);
        if (rc < 0) { return rc; }
    }
    return 0;
}

static uint32_t fat32_alloc_cluster(struct fat32_fs *fs, uint32_t prev_cluster)
{
    uint32_t max_c = fs->total_clusters + 2U;
    uint32_t start = fs->alloc_hint;
    if (start < 2U || start >= max_c) { start = 2U; }

    for (uint32_t pass = 0U; pass < 2U; pass++) {
        uint32_t lo = (pass == 0U) ? start : 2U;
        uint32_t hi = (pass == 0U) ? max_c : start;
        for (uint32_t c = lo; c < hi; c++) {
            uint32_t v = 0U;
            if (fat32_fat_get(fs, c, &v) < 0) { return 0U; }
            if (v == 0U) {
                if (fat32_fat_set(fs, c, FAT32_EOC_MARK) < 0) { return 0U; }
                memset(fs->cluster_buf, 0, fs->cluster_size);
                if (fat32_write_cluster(fs, c, fs->cluster_buf) < 0) {
                    (void)fat32_fat_set(fs, c, 0U);
                    return 0U;
                }
                if (prev_cluster >= 2U) {
                    if (fat32_fat_set(fs, prev_cluster, c) < 0) {
                        (void)fat32_fat_set(fs, c, 0U);
                        return 0U;
                    }
                }
                fs->alloc_hint = (c + 1U < max_c) ? (c + 1U) : 2U;
                return c;
            }
        }
    }
    return 0U;
}

static void fat32_free_chain(struct fat32_fs *fs, uint32_t start_cluster)
{
    uint32_t cur = start_cluster & FAT32_MASK;
    for (uint32_t steps = 0U; cur >= 2U && cur < fs->total_clusters + 2U && steps < FAT32_MAX_CHAIN; steps++) {
        uint32_t next = 0U;
        if (fat32_fat_get(fs, cur, &next) < 0) { break; }
        (void)fat32_fat_set(fs, cur, 0U);
        if (cur < fs->alloc_hint) { fs->alloc_hint = cur; }
        if (next >= FAT32_EOC_MIN || next < 2U) { break; }
        cur = next;
    }
}

static int fat32_nth_cluster(struct fat32_fs *fs, struct fat32_node_data *nd,
                             uint32_t index, bool allocate, uint32_t *out_clus)
{
    if (nd->first_cluster < 2U) {
        if (!allocate) { return -ENOENT; }
        uint32_t nc = fat32_alloc_cluster(fs, 0U);
        if (nc == 0U) { return -ENOSPC; }
        nd->first_cluster = nc;
        nd->cached_idx = 0U;
        nd->cached_cluster = nc;
    }

    uint32_t cur_idx = 0U;
    uint32_t cur_clus = nd->first_cluster;
    if (nd->cached_cluster >= 2U && nd->cached_idx <= index) {
        cur_idx = nd->cached_idx;
        cur_clus = nd->cached_cluster;
    }

    while (cur_idx < index) {
        uint32_t next = 0U;
        int rc = fat32_fat_get(fs, cur_clus, &next);
        if (rc < 0) { return rc; }
        if (next >= FAT32_EOC_MIN || next < 2U) {
            if (!allocate) { return -ENOENT; }
            uint32_t nc = fat32_alloc_cluster(fs, cur_clus);
            if (nc == 0U) { return -ENOSPC; }
            next = nc;
        }
        cur_clus = next;
        cur_idx++;
    }

    nd->cached_idx = cur_idx;
    nd->cached_cluster = cur_clus;
    *out_clus = cur_clus;
    return 0;
}

/* ---- 8.3 & VFAT LFN Helpers ---- */
static uint8_t fat32_sfn_checksum(const uint8_t sfn[11])
{
    uint8_t sum = 0U;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1U) ? 0x80U : 0U) + (sum >> 1) + sfn[i]);
    }
    return sum;
}

static void fat32_decode_sfn(const struct fat32_dirent_disk *de, char out[VFS_NAME_MAX + 1U])
{
    bool lower_base = (de->ntres & 0x08U) != 0U;
    bool lower_ext  = (de->ntres & 0x10U) != 0U;

    size_t b_end = 8U;
    while (b_end > 0U && de->name[b_end - 1U] == ' ') { b_end--; }
    size_t e_end = 3U;
    while (e_end > 0U && de->name[8U + e_end - 1U] == ' ') { e_end--; }

    size_t pos = 0U;
    for (size_t i = 0U; i < b_end && pos < VFS_NAME_MAX; i++) {
        char c = (char)de->name[i];
        out[pos++] = lower_base ? to_lower_ascii(c) : c;
    }
    if (e_end > 0U && pos < VFS_NAME_MAX) {
        out[pos++] = '.';
        for (size_t i = 0U; i < e_end && pos < VFS_NAME_MAX; i++) {
            char c = (char)de->name[8U + i];
            out[pos++] = lower_ext ? to_lower_ascii(c) : c;
        }
    }
    out[pos] = '\0';
}

static bool is_valid_sfn_char(char c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        return true;
    }
    switch (c) {
        case '_': case '-': case '$': case '%': case '~': case '!': case '#':
        case '&': case '(': case ')': case '@': case '^': case '{': case '}':
            return true;
        default:
            return false;
    }
}

/* Check if name fits directly into 8.3 without LFN, and emit 11-byte SFN + ntres */
static bool fat32_try_exact_sfn(const char *name, uint8_t sfn[11], uint8_t *ntres_out)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.') { return false; }
    memset(sfn, ' ', 11U);
    *ntres_out = 0U;

    const char *dot = NULL;
    size_t len = 0U;
    for (const char *p = name; *p != '\0'; p++, len++) {
        if (*p == '.') {
            if (dot != NULL) { return false; } /* multiple dots need LFN */
            dot = p;
        } else if (!is_valid_sfn_char(*p)) {
            return false;
        }
    }

    size_t base_len = (dot != NULL) ? (size_t)(dot - name) : len;
    size_t ext_len  = (dot != NULL) ? (len - base_len - 1U) : 0U;
    if (base_len == 0U || base_len > 8U || ext_len > 3U) { return false; }
    if (dot != NULL && ext_len == 0U) { return false; }

    bool base_up = false, base_lo = false;
    for (size_t i = 0U; i < base_len; i++) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') { base_up = true; }
        if (c >= 'a' && c <= 'z') { base_lo = true; }
        sfn[i] = (uint8_t)to_upper_ascii(c);
    }
    bool ext_up = false, ext_lo = false;
    for (size_t i = 0U; i < ext_len; i++) {
        char c = dot[1U + i];
        if (c >= 'A' && c <= 'Z') { ext_up = true; }
        if (c >= 'a' && c <= 'z') { ext_lo = true; }
        sfn[8U + i] = (uint8_t)to_upper_ascii(c);
    }
    if ((base_up && base_lo) || (ext_up && ext_lo)) {
        return false; /* Mixed case requires LFN to preserve exact casing */
    }
    if (base_lo && !base_up) { *ntres_out |= 0x08U; }
    if (ext_lo && !ext_up)   { *ntres_out |= 0x10U; }
    return true;
}

static void fat32_make_sfn_alias(const char *name, uint32_t seq, uint8_t sfn[11])
{
    memset(sfn, ' ', 11U);
    const char *last_dot = NULL;
    for (const char *p = name; *p != '\0'; p++) {
        if (*p == '.') { last_dot = p; }
    }
    const char *base_end = (last_dot != NULL && last_dot != name) ? last_dot : (name + strlen(name));

    char suffix[8];
    size_t slen = 0U;
    suffix[slen++] = '~';
    if (seq >= 100U) { suffix[slen++] = (char)('0' + ((seq / 100U) % 10U)); }
    if (seq >= 10U)  { suffix[slen++] = (char)('0' + ((seq / 10U) % 10U)); }
    suffix[slen++] = (char)('0' + (seq % 10U));

    size_t max_base = (8U > slen) ? (8U - slen) : 1U;
    size_t bi = 0U;
    for (const char *p = name; p < base_end && bi < max_base; p++) {
        if (is_valid_sfn_char(*p)) {
            sfn[bi++] = (uint8_t)to_upper_ascii(*p);
        }
    }
    if (bi == 0U) { sfn[bi++] = 'F'; }
    for (size_t i = 0U; i < slen && bi < 8U; i++) {
        sfn[bi++] = (uint8_t)suffix[i];
    }

    if (last_dot != NULL && last_dot != name) {
        size_t ei = 0U;
        for (const char *p = last_dot + 1U; *p != '\0' && ei < 3U; p++) {
            if (is_valid_sfn_char(*p)) {
                sfn[8U + ei++] = (uint8_t)to_upper_ascii(*p);
            }
        }
    }
}

/* ---- Directory Slot I/O ---- */
static int fat32_dir_read_slot(struct fat32_fs *fs, uint32_t dir_cluster,
                               uint32_t slot_idx, struct fat32_dirent_disk *out)
{
    uint32_t entries_per_clus = fs->cluster_size / 32U;
    uint32_t clus_idx = slot_idx / entries_per_clus;
    uint32_t in_clus  = slot_idx % entries_per_clus;

    uint32_t cur = dir_cluster;
    for (uint32_t i = 0U; i < clus_idx; i++) {
        uint32_t next = 0U;
        int rc = fat32_fat_get(fs, cur, &next);
        if (rc < 0) { return rc; }
        if (next >= FAT32_EOC_MIN || next < 2U) { return -ENOENT; }
        cur = next;
    }

    uint32_t byte_off = in_clus * 32U;
    uint64_t lba = cluster_to_lba(fs, cur) + (uint64_t)(byte_off / 512U);
    uint8_t sec[512];
    int rc = blkdev_read(fs->dev, lba, 1U, sec);
    if (rc < 0) { return rc; }
    memcpy(out, sec + (byte_off % 512U), 32U);
    return 0;
}

static int fat32_dir_write_slot(struct fat32_fs *fs, uint32_t dir_cluster,
                                uint32_t slot_idx, const void *slot32, bool grow_dir)
{
    uint32_t entries_per_clus = fs->cluster_size / 32U;
    uint32_t clus_idx = slot_idx / entries_per_clus;
    uint32_t in_clus  = slot_idx % entries_per_clus;

    uint32_t cur = dir_cluster;
    for (uint32_t i = 0U; i < clus_idx; i++) {
        uint32_t next = 0U;
        int rc = fat32_fat_get(fs, cur, &next);
        if (rc < 0) { return rc; }
        if (next >= FAT32_EOC_MIN || next < 2U) {
            if (!grow_dir) { return -ENOENT; }
            uint32_t nc = fat32_alloc_cluster(fs, cur);
            if (nc == 0U) { return -ENOSPC; }
            next = nc;
        }
        cur = next;
    }

    uint32_t byte_off = in_clus * 32U;
    uint64_t lba = cluster_to_lba(fs, cur) + (uint64_t)(byte_off / 512U);
    uint8_t sec[512];
    int rc = blkdev_read(fs->dev, lba, 1U, sec);
    if (rc < 0) { return rc; }
    memcpy(sec + (byte_off % 512U), slot32, 32U);
    return blkdev_write(fs->dev, lba, 1U, sec);
}

/* Scan directory for either a matching name (match_name != NULL) or the N-th visible entry */
static int fat32_dir_scan(struct fat32_fs *fs, uint32_t dir_cluster,
                          const char *match_name, size_t want_visible_idx,
                          const uint8_t *check_sfn11, bool *sfn_exists_out,
                          struct fat32_found_entry *out)
{
    if (sfn_exists_out != NULL) { *sfn_exists_out = false; }

    uint32_t entries_per_clus = fs->cluster_size / 32U;
    uint32_t cur = dir_cluster;
    uint32_t slot_base = 0U;
    size_t visible = 0U;

    bool lfn_active = false;
    uint8_t lfn_cksum = 0U;
    uint32_t lfn_start = 0U;
    char lfn_buf[260];
    memset(lfn_buf, 0, sizeof(lfn_buf));

    for (uint32_t cstep = 0U; cur >= 2U && cur < fs->total_clusters + 2U && cstep < 4096U; cstep++) {
        if (fat32_read_cluster(fs, cur, fs->cluster_buf) < 0) { return -EIO; }

        for (uint32_t i = 0U; i < entries_per_clus; i++) {
            uint32_t slot_idx = slot_base + i;
            const struct fat32_dirent_disk *de =
                (const struct fat32_dirent_disk *)(fs->cluster_buf + (size_t)i * 32U);

            if (de->name[0] == 0x00U) { return -ENOENT; }
            if (de->name[0] == 0xE5U) { lfn_active = false; continue; }

            if (de->attr == FAT32_ATTR_LFN) {
                const struct fat32_lfn_disk *lfn = (const struct fat32_lfn_disk *)de;
                uint8_t seq = (uint8_t)(lfn->ord & 0x1FU);
                if ((lfn->ord & 0x40U) != 0U) {
                    memset(lfn_buf, 0, sizeof(lfn_buf));
                    lfn_active = (seq >= 1U && seq <= 20U);
                    lfn_cksum = lfn->chksum;
                    lfn_start = slot_idx;
                }
                if (lfn_active && seq >= 1U && seq <= 20U && lfn->chksum == lfn_cksum) {
                    size_t base = (size_t)(seq - 1U) * 13U;
                    uint16_t chars[13];
                    memcpy(&chars[0],  lfn->name1, 10U);
                    memcpy(&chars[5],  lfn->name2, 12U);
                    memcpy(&chars[11], lfn->name3, 4U);
                    for (size_t k = 0U; k < 13U && base + k < sizeof(lfn_buf) - 1U; k++) {
                        uint16_t u = chars[k];
                        if (u == 0x0000U || u == 0xFFFFU) {
                            lfn_buf[base + k] = '\0';
                            break;
                        }
                        lfn_buf[base + k] = (u >= 0x20U && u <= 0x7EU) ? (char)u : '_';
                    }
                }
                continue;
            }

            if ((de->attr & FAT32_ATTR_VOLUME_ID) != 0U) {
                lfn_active = false;
                continue;
            }

            if (check_sfn11 != NULL && memcmp(de->name, check_sfn11, 11U) == 0) {
                if (sfn_exists_out != NULL) { *sfn_exists_out = true; }
                return 0;
            }

            char decoded[VFS_NAME_MAX + 1U];
            uint32_t entry_lfn_start = slot_idx;
            if (lfn_active && fat32_sfn_checksum(de->name) == lfn_cksum && lfn_buf[0] != '\0') {
                strlcpy(decoded, lfn_buf, sizeof(decoded));
                entry_lfn_start = lfn_start;
            } else {
                fat32_decode_sfn(de, decoded);
            }
            lfn_active = false;

            if (strcmp(decoded, ".") == 0 || strcmp(decoded, "..") == 0) {
                continue;
            }

            if (check_sfn11 != NULL) { continue; }

            if (match_name != NULL) {
                if (fat32_name_eq(decoded, match_name)) {
                    if (out != NULL) {
                        out->lfn_start = entry_lfn_start;
                        out->entry_index = slot_idx;
                        out->raw = *de;
                        strlcpy(out->name, decoded, sizeof(out->name));
                    }
                    return 0;
                }
            } else {
                if (visible == want_visible_idx) {
                    if (out != NULL) {
                        out->lfn_start = entry_lfn_start;
                        out->entry_index = slot_idx;
                        out->raw = *de;
                        strlcpy(out->name, decoded, sizeof(out->name));
                    }
                    return 0;
                }
                visible++;
            }
        }

        uint32_t next = 0U;
        if (fat32_fat_get(fs, cur, &next) < 0 || next >= FAT32_EOC_MIN || next < 2U) {
            break;
        }
        cur = next;
        slot_base += entries_per_clus;
    }

    return -ENOENT;
}

static int fat32_dir_alloc_slots(struct fat32_fs *fs, uint32_t dir_cluster,
                                 uint32_t needed, uint32_t *first_slot_out)
{
    uint32_t entries_per_clus = fs->cluster_size / 32U;
    uint32_t cur = dir_cluster;
    uint32_t slot_base = 0U;
    uint32_t run_start = 0U;
    uint32_t run_len = 0U;
    uint32_t end_slot = 0U;

    for (uint32_t cstep = 0U; cur >= 2U && cur < fs->total_clusters + 2U && cstep < 4096U; cstep++) {
        if (fat32_read_cluster(fs, cur, fs->cluster_buf) < 0) { return -EIO; }

        for (uint32_t i = 0U; i < entries_per_clus; i++) {
            uint32_t slot_idx = slot_base + i;
            uint8_t b0 = fs->cluster_buf[(size_t)i * 32U];
            if (b0 == 0x00U || b0 == 0xE5U) {
                if (run_len == 0U) { run_start = slot_idx; }
                run_len++;
                if (run_len >= needed) {
                    *first_slot_out = run_start;
                    return 0;
                }
                if (b0 == 0x00U) {
                    /* All remaining slots in this cluster (and any newly grown cluster) are free! */
                    *first_slot_out = run_start;
                    return 0;
                }
            } else {
                run_len = 0U;
            }
            end_slot = slot_idx + 1U;
        }

        uint32_t next = 0U;
        if (fat32_fat_get(fs, cur, &next) < 0) { return -EIO; }
        if (next >= FAT32_EOC_MIN || next < 2U) {
            /* Grow directory by 1 cluster (zeroed) */
            uint32_t nc = fat32_alloc_cluster(fs, cur);
            if (nc == 0U) { return -ENOSPC; }
            *first_slot_out = (run_len > 0U) ? run_start : end_slot;
            return 0;
        }
        cur = next;
        slot_base += entries_per_clus;
    }
    return -ENOSPC;
}

static int fat32_dir_create_entry(struct fat32_fs *fs, uint32_t dir_cluster,
                                  const char *name, uint8_t attr,
                                  uint32_t first_cluster, uint32_t file_size,
                                  uint32_t *lfn_start_out, uint32_t *entry_idx_out)
{
    uint8_t sfn[11];
    uint8_t ntres = 0U;
    bool need_lfn = !fat32_try_exact_sfn(name, sfn, &ntres);

    if (need_lfn) {
        bool unique = false;
        for (uint32_t seq = 1U; seq < 999U; seq++) {
            fat32_make_sfn_alias(name, seq, sfn);
            bool exists = false;
            (void)fat32_dir_scan(fs, dir_cluster, NULL, 0U, sfn, &exists, NULL);
            if (!exists) { unique = true; break; }
        }
        if (!unique) { return -ENOSPC; }
    }

    size_t nlen = strlen(name);
    uint32_t lfn_count = need_lfn ? (uint32_t)((nlen + 12U) / 13U) : 0U;
    uint32_t total_slots = lfn_count + 1U;

    uint32_t start_slot = 0U;
    int rc = fat32_dir_alloc_slots(fs, dir_cluster, total_slots, &start_slot);
    if (rc < 0) { return rc; }

    uint8_t cksum = fat32_sfn_checksum(sfn);
    for (uint32_t idx = 0U; idx < lfn_count; idx++) {
        uint32_t seq = lfn_count - idx; /* 1-based, written in reverse order */
        struct fat32_lfn_disk lfn;
        memset(&lfn, 0xFF, sizeof(lfn));
        lfn.ord = (uint8_t)(seq | ((idx == 0U) ? 0x40U : 0x00U));
        lfn.attr = FAT32_ATTR_LFN;
        lfn.type = 0U;
        lfn.chksum = cksum;
        lfn.fst_clus_lo = 0U;

        uint16_t chars[13];
        size_t base = (size_t)(seq - 1U) * 13U;
        for (size_t k = 0U; k < 13U; k++) {
            if (base + k < nlen) { chars[k] = (uint16_t)(uint8_t)name[base + k]; }
            else if (base + k == nlen) { chars[k] = 0x0000U; }
            else { chars[k] = 0xFFFFU; }
        }
        memcpy(lfn.name1, &chars[0], 10U);
        memcpy(lfn.name2, &chars[5], 12U);
        memcpy(lfn.name3, &chars[11], 4U);

        rc = fat32_dir_write_slot(fs, dir_cluster, start_slot + idx, &lfn, true);
        if (rc < 0) { return rc; }
    }

    struct fat32_dirent_disk de;
    memset(&de, 0, sizeof(de));
    memcpy(de.name, sfn, 11U);
    de.attr = attr;
    de.ntres = ntres;
    dirent_set_first_cluster(&de, first_cluster);
    de.file_size = file_size;

    rc = fat32_dir_write_slot(fs, dir_cluster, start_slot + lfn_count, &de, true);
    if (rc < 0) { return rc; }

    if (lfn_start_out != NULL) { *lfn_start_out = start_slot; }
    if (entry_idx_out != NULL) { *entry_idx_out = start_slot + lfn_count; }
    return 0;
}

static int fat32_dir_mark_deleted(struct fat32_fs *fs, uint32_t dir_cluster,
                                  uint32_t lfn_start, uint32_t entry_idx)
{
    uint8_t del[32];
    memset(del, 0, sizeof(del));
    del[0] = 0xE5U;
    for (uint32_t s = lfn_start; s <= entry_idx; s++) {
        int rc = fat32_dir_write_slot(fs, dir_cluster, s, del, false);
        if (rc < 0) { return rc; }
    }
    return 0;
}

static int fat32_sync_node_dirent(struct fat32_fs *fs, struct vfs_node *node)
{
    struct fat32_node_data *nd = (struct fat32_node_data *)node->fs_data;
    if (nd == NULL || nd->is_root) { return 0; }

    struct fat32_dirent_disk de;
    int rc = fat32_dir_read_slot(fs, nd->parent_cluster, nd->entry_index, &de);
    if (rc < 0) { return rc; }
    dirent_set_first_cluster(&de, nd->first_cluster);
    de.file_size = (node->type == VFS_TYPE_DIR) ? 0U : (uint32_t)node->size;
    return fat32_dir_write_slot(fs, nd->parent_cluster, nd->entry_index, &de, false);
}

/* ---- Vnode Cache ---- */
static struct vfs_node *fat32_get_vnode_locked(struct fat32_fs *fs, struct vfs_node *parent,
                                               uint32_t parent_clus, uint32_t lfn_start,
                                               uint32_t entry_idx, uint32_t first_clus,
                                               uint8_t attr, uint32_t file_size, bool is_root)
{
    uint64_t ino = fat32_make_ino(parent_clus, entry_idx, is_root);
    for (size_t i = 0U; i < FAT32_CACHE_SIZE; i++) {
        if (fs->cache[i] != NULL && fs->cache[i]->ino == ino) {
            vfs_node_ref(fs->cache[i]);
            return fs->cache[i];
        }
    }

    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    struct fat32_node_data *nd = (struct fat32_node_data *)kcalloc(1U, sizeof(struct fat32_node_data));
    if (node == NULL || nd == NULL) {
        if (node != NULL) { kfree(node); }
        if (nd != NULL)   { kfree(nd); }
        return NULL;
    }

    nd->fs = fs;
    nd->is_root = is_root;
    nd->first_cluster = first_clus;
    nd->parent_cluster = parent_clus;
    nd->entry_index = entry_idx;
    nd->lfn_start = lfn_start;
    nd->attr = attr;

    bool is_dir = is_root || ((attr & FAT32_ATTR_DIRECTORY) != 0U);
    node->ino      = ino;
    node->type     = is_dir ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    node->mode     = is_dir ? 0755U : 0644U;
    node->size     = is_dir ? 0ULL : (uint64_t)file_size;
    node->nlink    = is_dir ? 2U : 1U;
    node->refcount = 1U;
    node->ops      = &fat32_ops;
    node->parent   = parent;
    node->fs_data  = nd;

    for (size_t i = 0U; i < FAT32_CACHE_SIZE; i++) {
        if (fs->cache[i] == NULL) {
            fs->cache[i] = node;
            break;
        }
    }
    return node;
}

static void fat32_evict_cache_ino(struct fat32_fs *fs, uint64_t ino)
{
    for (size_t i = 0U; i < FAT32_CACHE_SIZE; i++) {
        if (fs->cache[i] != NULL && fs->cache[i]->ino == ino) {
            fs->cache[i] = NULL;
            return;
        }
    }
}

/* ---- VFS Operations ---- */
static void fat32_release(struct vfs_node *node)
{
    if (node == NULL) { return; }
    struct fat32_node_data *nd = (struct fat32_node_data *)node->fs_data;
    if (nd != NULL && nd->fs != NULL) {
        struct fat32_fs *fs = nd->fs;
        fat32_lock(fs);
        for (size_t i = 0U; i < FAT32_CACHE_SIZE; i++) {
            if (fs->cache[i] == node) {
                fs->cache[i] = NULL;
                break;
            }
        }
        fat32_unlock(fs);
        kfree(nd);
    }
    kfree(node);
}

static int64_t fat32_read(struct vfs_node *node, uint64_t offset, void *buf, size_t count)
{
    if (node == NULL || buf == NULL || node->type != VFS_TYPE_FILE) { return -EINVAL; }
    if (count == 0U || offset >= node->size) { return 0; }

    struct fat32_node_data *nd = (struct fat32_node_data *)node->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    if (offset >= node->size) { fat32_unlock(fs); return 0; }
    uint64_t remain = node->size - offset;
    if ((uint64_t)count > remain) { count = (size_t)remain; }

    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0U;
    while (done < count) {
        uint64_t cur_off = offset + (uint64_t)done;
        uint32_t clus_idx = (uint32_t)(cur_off / (uint64_t)fs->cluster_size);
        uint32_t in_clus  = (uint32_t)(cur_off % (uint64_t)fs->cluster_size);
        size_t   chunk    = (size_t)(fs->cluster_size - in_clus);
        if (chunk > count - done) { chunk = count - done; }

        uint32_t clus = 0U;
        int rc = fat32_nth_cluster(fs, nd, clus_idx, false, &clus);
        if (rc < 0) {
            fat32_unlock(fs);
            return (done > 0U) ? (int64_t)done : (int64_t)rc;
        }
        rc = fat32_read_cluster(fs, clus, fs->cluster_buf);
        if (rc < 0) {
            fat32_unlock(fs);
            return (done > 0U) ? (int64_t)done : (int64_t)rc;
        }
        memcpy(dst + done, fs->cluster_buf + in_clus, chunk);
        done += chunk;
    }

    fat32_unlock(fs);
    return (int64_t)done;
}

static int64_t fat32_write(struct vfs_node *node, uint64_t offset, const void *buf, size_t count)
{
    if (node == NULL || buf == NULL || node->type != VFS_TYPE_FILE) { return -EINVAL; }
    if (count == 0U) { return 0; }
    if (offset + (uint64_t)count > 0xFFFFFFFFULL) { return -EFBIG; }

    struct fat32_node_data *nd = (struct fat32_node_data *)node->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0U;
    while (done < count) {
        uint64_t cur_off = offset + (uint64_t)done;
        uint32_t clus_idx = (uint32_t)(cur_off / (uint64_t)fs->cluster_size);
        uint32_t in_clus  = (uint32_t)(cur_off % (uint64_t)fs->cluster_size);
        size_t   chunk    = (size_t)(fs->cluster_size - in_clus);
        if (chunk > count - done) { chunk = count - done; }

        uint32_t clus = 0U;
        int rc = fat32_nth_cluster(fs, nd, clus_idx, true, &clus);
        if (rc < 0) {
            if (done > 0U) {
                if (offset + (uint64_t)done > node->size) { node->size = offset + (uint64_t)done; }
                (void)fat32_sync_node_dirent(fs, node);
            }
            fat32_unlock(fs);
            return (done > 0U) ? (int64_t)done : (int64_t)rc;
        }

        if (in_clus != 0U || chunk < fs->cluster_size) {
            rc = fat32_read_cluster(fs, clus, fs->cluster_buf);
            if (rc < 0) { fat32_unlock(fs); return (done > 0U) ? (int64_t)done : (int64_t)rc; }
        }
        memcpy(fs->cluster_buf + in_clus, src + done, chunk);
        rc = fat32_write_cluster(fs, clus, fs->cluster_buf);
        if (rc < 0) {
            fat32_unlock(fs);
            return (done > 0U) ? (int64_t)done : (int64_t)rc;
        }
        done += chunk;
    }

    if (offset + (uint64_t)done > node->size) {
        node->size = offset + (uint64_t)done;
    }
    int sync_rc = fat32_sync_node_dirent(fs, node);
    fat32_unlock(fs);
    return (sync_rc < 0) ? (int64_t)sync_rc : (int64_t)done;
}

static int fat32_truncate(struct vfs_node *node, uint64_t new_size)
{
    if (node == NULL || node->type != VFS_TYPE_FILE) { return -EINVAL; }
    if (new_size > 0xFFFFFFFFULL) { return -EFBIG; }

    struct fat32_node_data *nd = (struct fat32_node_data *)node->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    if (new_size == 0ULL) {
        if (nd->first_cluster >= 2U) {
            fat32_free_chain(fs, nd->first_cluster);
            nd->first_cluster = 0U;
            nd->cached_idx = 0U;
            nd->cached_cluster = 0U;
        }
    } else if (new_size < node->size) {
        uint32_t keep_clusters = (uint32_t)((new_size + (uint64_t)fs->cluster_size - 1ULL) /
                                            (uint64_t)fs->cluster_size);
        uint32_t last_clus = 0U;
        if (keep_clusters > 0U && fat32_nth_cluster(fs, nd, keep_clusters - 1U, false, &last_clus) == 0) {
            uint32_t next = 0U;
            if (fat32_fat_get(fs, last_clus, &next) == 0 && next >= 2U && next < FAT32_EOC_MIN) {
                (void)fat32_fat_set(fs, last_clus, FAT32_EOC_MARK);
                fat32_free_chain(fs, next);
            }
        }
    } else if (new_size > node->size) {
        uint32_t need_last = (uint32_t)((new_size - 1ULL) / (uint64_t)fs->cluster_size);
        uint32_t dummy = 0U;
        int rc = fat32_nth_cluster(fs, nd, need_last, true, &dummy);
        if (rc < 0) { fat32_unlock(fs); return rc; }
    }

    node->size = new_size;
    int rc = fat32_sync_node_dirent(fs, node);
    fat32_unlock(fs);
    return rc;
}

static int fat32_lookup(struct vfs_node *dir, const char *name, struct vfs_node **out)
{
    if (dir == NULL || name == NULL || out == NULL || dir->type != VFS_TYPE_DIR) {
        return -EINVAL;
    }
    if (strcmp(name, ".") == 0) {
        vfs_node_ref(dir);
        *out = dir;
        return 0;
    }
    if (strcmp(name, "..") == 0) {
        struct vfs_node *p = (dir->parent != NULL) ? dir->parent : dir;
        vfs_node_ref(p);
        *out = p;
        return 0;
    }

    struct fat32_node_data *nd = (struct fat32_node_data *)dir->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    struct fat32_found_entry fe;
    int rc = fat32_dir_scan(fs, nd->first_cluster, name, 0U, NULL, NULL, &fe);
    if (rc < 0) { fat32_unlock(fs); return rc; }

    struct vfs_node *child = fat32_get_vnode_locked(
        fs, dir, nd->first_cluster, fe.lfn_start, fe.entry_index,
        dirent_first_cluster(&fe.raw), fe.raw.attr, fe.raw.file_size, false
    );
    fat32_unlock(fs);
    if (child == NULL) { return -ENOMEM; }
    *out = child;
    return 0;
}

static int fat32_create(struct vfs_node *dir, const char *name, uint32_t mode, struct vfs_node **out)
{
    (void)mode;
    if (dir == NULL || name == NULL || name[0] == '\0' || strlen(name) > VFS_NAME_MAX ||
        dir->type != VFS_TYPE_DIR) {
        return -EINVAL;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) { return -EINVAL; }

    struct fat32_node_data *nd = (struct fat32_node_data *)dir->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    if (fat32_dir_scan(fs, nd->first_cluster, name, 0U, NULL, NULL, NULL) == 0) {
        fat32_unlock(fs);
        return -EEXIST;
    }

    uint32_t lfn_start = 0U, entry_idx = 0U;
    int rc = fat32_dir_create_entry(fs, nd->first_cluster, name, FAT32_ATTR_ARCHIVE,
                                    0U, 0U, &lfn_start, &entry_idx);
    if (rc < 0) { fat32_unlock(fs); return rc; }

    struct vfs_node *child = fat32_get_vnode_locked(
        fs, dir, nd->first_cluster, lfn_start, entry_idx, 0U, FAT32_ATTR_ARCHIVE, 0U, false
    );
    fat32_unlock(fs);
    if (child == NULL) { return -ENOMEM; }
    if (out != NULL) { *out = child; }
    else { vfs_node_unref(child); }
    return 0;
}

static int fat32_mkdir(struct vfs_node *dir, const char *name, uint32_t mode, struct vfs_node **out)
{
    (void)mode;
    if (dir == NULL || name == NULL || name[0] == '\0' || strlen(name) > VFS_NAME_MAX ||
        dir->type != VFS_TYPE_DIR) {
        return -EINVAL;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) { return -EINVAL; }

    struct fat32_node_data *nd = (struct fat32_node_data *)dir->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    if (fat32_dir_scan(fs, nd->first_cluster, name, 0U, NULL, NULL, NULL) == 0) {
        fat32_unlock(fs);
        return -EEXIST;
    }

    uint32_t new_clus = fat32_alloc_cluster(fs, 0U);
    if (new_clus == 0U) { fat32_unlock(fs); return -ENOSPC; }

    /* Populate standard '.' and '..' entries in new directory cluster */
    memset(fs->cluster_buf, 0, fs->cluster_size);
    struct fat32_dirent_disk *dot = (struct fat32_dirent_disk *)(fs->cluster_buf + 0U);
    struct fat32_dirent_disk *dotdot = (struct fat32_dirent_disk *)(fs->cluster_buf + 32U);
    memset(dot->name, ' ', 11U); dot->name[0] = '.';
    dot->attr = FAT32_ATTR_DIRECTORY;
    dirent_set_first_cluster(dot, new_clus);

    memset(dotdot->name, ' ', 11U); dotdot->name[0] = '.'; dotdot->name[1] = '.';
    dotdot->attr = FAT32_ATTR_DIRECTORY;
    dirent_set_first_cluster(dotdot, nd->is_root ? 0U : nd->first_cluster);

    int rc = fat32_write_cluster(fs, new_clus, fs->cluster_buf);
    if (rc < 0) {
        fat32_free_chain(fs, new_clus);
        fat32_unlock(fs);
        return rc;
    }

    uint32_t lfn_start = 0U, entry_idx = 0U;
    rc = fat32_dir_create_entry(fs, nd->first_cluster, name, FAT32_ATTR_DIRECTORY,
                                new_clus, 0U, &lfn_start, &entry_idx);
    if (rc < 0) {
        fat32_free_chain(fs, new_clus);
        fat32_unlock(fs);
        return rc;
    }

    struct vfs_node *child = fat32_get_vnode_locked(
        fs, dir, nd->first_cluster, lfn_start, entry_idx, new_clus, FAT32_ATTR_DIRECTORY, 0U, false
    );
    fat32_unlock(fs);
    if (child == NULL) { return -ENOMEM; }
    if (out != NULL) { *out = child; }
    else { vfs_node_unref(child); }
    return 0;
}

static int fat32_unlink(struct vfs_node *dir, const char *name)
{
    if (dir == NULL || name == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }
    struct fat32_node_data *nd = (struct fat32_node_data *)dir->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    struct fat32_found_entry fe;
    int rc = fat32_dir_scan(fs, nd->first_cluster, name, 0U, NULL, NULL, &fe);
    if (rc < 0) { fat32_unlock(fs); return rc; }
    if ((fe.raw.attr & FAT32_ATTR_DIRECTORY) != 0U) {
        fat32_unlock(fs);
        return -EISDIR;
    }

    uint32_t first_clus = dirent_first_cluster(&fe.raw);
    rc = fat32_dir_mark_deleted(fs, nd->first_cluster, fe.lfn_start, fe.entry_index);
    if (rc == 0) {
        fat32_evict_cache_ino(fs, fat32_make_ino(nd->first_cluster, fe.entry_index, false));
        if (first_clus >= 2U) { fat32_free_chain(fs, first_clus); }
    }
    fat32_unlock(fs);
    return rc;
}

static int fat32_rmdir(struct vfs_node *dir, const char *name)
{
    if (dir == NULL || name == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) { return -EINVAL; }

    struct fat32_node_data *nd = (struct fat32_node_data *)dir->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    struct fat32_found_entry fe;
    int rc = fat32_dir_scan(fs, nd->first_cluster, name, 0U, NULL, NULL, &fe);
    if (rc < 0) { fat32_unlock(fs); return rc; }
    if ((fe.raw.attr & FAT32_ATTR_DIRECTORY) == 0U) {
        fat32_unlock(fs);
        return -ENOTDIR;
    }

    uint32_t child_clus = dirent_first_cluster(&fe.raw);
    /* Verify directory contains no visible entries */
    if (child_clus >= 2U &&
        fat32_dir_scan(fs, child_clus, NULL, 0U, NULL, NULL, NULL) == 0) {
        fat32_unlock(fs);
        return -ENOTEMPTY;
    }

    rc = fat32_dir_mark_deleted(fs, nd->first_cluster, fe.lfn_start, fe.entry_index);
    if (rc == 0) {
        fat32_evict_cache_ino(fs, fat32_make_ino(nd->first_cluster, fe.entry_index, false));
        if (child_clus >= 2U) { fat32_free_chain(fs, child_clus); }
    }
    fat32_unlock(fs);
    return rc;
}

static int fat32_rename(struct vfs_node *old_dir, const char *old_name,
                        struct vfs_node *new_dir, const char *new_name)
{
    if (old_dir == NULL || old_name == NULL || new_dir == NULL || new_name == NULL ||
        old_name[0] == '\0' || new_name[0] == '\0' || strlen(new_name) > VFS_NAME_MAX ||
        old_dir->type != VFS_TYPE_DIR || new_dir->type != VFS_TYPE_DIR) {
        return -EINVAL;
    }
    struct fat32_node_data *ond = (struct fat32_node_data *)old_dir->fs_data;
    struct fat32_node_data *nnd = (struct fat32_node_data *)new_dir->fs_data;
    if (ond == NULL || nnd == NULL || ond->fs != nnd->fs) { return -EXDEV; }

    struct fat32_fs *fs = ond->fs;
    fat32_lock(fs);

    struct fat32_found_entry src;
    int rc = fat32_dir_scan(fs, ond->first_cluster, old_name, 0U, NULL, NULL, &src);
    if (rc < 0) { fat32_unlock(fs); return rc; }

    if (ond->first_cluster == nnd->first_cluster && fat32_name_eq(old_name, new_name)) {
        fat32_unlock(fs);
        return 0;
    }

    /* If destination exists: replace file (reject replacing non-empty dir or type mismatch) */
    struct fat32_found_entry dst;
    if (fat32_dir_scan(fs, nnd->first_cluster, new_name, 0U, NULL, NULL, &dst) == 0) {
        if ((dst.raw.attr & FAT32_ATTR_DIRECTORY) != 0U) {
            fat32_unlock(fs);
            return -EISDIR;
        }
        if ((src.raw.attr & FAT32_ATTR_DIRECTORY) != 0U) {
            fat32_unlock(fs);
            return -ENOTDIR;
        }
        uint32_t dclus = dirent_first_cluster(&dst.raw);
        (void)fat32_dir_mark_deleted(fs, nnd->first_cluster, dst.lfn_start, dst.entry_index);
        fat32_evict_cache_ino(fs, fat32_make_ino(nnd->first_cluster, dst.entry_index, false));
        if (dclus >= 2U) { fat32_free_chain(fs, dclus); }
    }

    uint32_t src_clus = dirent_first_cluster(&src.raw);
    uint32_t new_lfn = 0U, new_ent = 0U;
    rc = fat32_dir_create_entry(fs, nnd->first_cluster, new_name, src.raw.attr,
                                src_clus, src.raw.file_size, &new_lfn, &new_ent);
    if (rc < 0) { fat32_unlock(fs); return rc; }

    /* If moving a directory to a different parent, update its '..' entry */
    if ((src.raw.attr & FAT32_ATTR_DIRECTORY) != 0U &&
        ond->first_cluster != nnd->first_cluster && src_clus >= 2U) {
        struct fat32_dirent_disk dotdot;
        if (fat32_dir_read_slot(fs, src_clus, 1U, &dotdot) == 0) {
            dirent_set_first_cluster(&dotdot, nnd->is_root ? 0U : nnd->first_cluster);
            (void)fat32_dir_write_slot(fs, src_clus, 1U, &dotdot, false);
        }
    }

    (void)fat32_dir_mark_deleted(fs, ond->first_cluster, src.lfn_start, src.entry_index);
    fat32_evict_cache_ino(fs, fat32_make_ino(ond->first_cluster, src.entry_index, false));
    fat32_unlock(fs);
    return 0;
}

static int fat32_readdir(struct vfs_node *dir, size_t index, struct vfs_dirent *out)
{
    if (dir == NULL || out == NULL || dir->type != VFS_TYPE_DIR) { return -EINVAL; }

    struct fat32_node_data *nd = (struct fat32_node_data *)dir->fs_data;
    struct fat32_fs *fs = nd->fs;
    fat32_lock(fs);

    struct fat32_found_entry fe;
    int rc = fat32_dir_scan(fs, nd->first_cluster, NULL, index, NULL, NULL, &fe);
    fat32_unlock(fs);
    if (rc < 0) { return rc; }

    bool is_dir = (fe.raw.attr & FAT32_ATTR_DIRECTORY) != 0U;
    out->ino  = fat32_make_ino(nd->first_cluster, fe.entry_index, false);
    out->type = is_dir ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    out->mode = is_dir ? 0755U : 0644U;
    out->size = is_dir ? 0ULL : (uint64_t)fe.raw.file_size;
    strlcpy(out->name, fe.name, sizeof(out->name));
    return 0;
}

static const struct vfs_ops fat32_ops = {
    .read     = fat32_read,
    .write    = fat32_write,
    .truncate = fat32_truncate,
    .lookup   = fat32_lookup,
    .create   = fat32_create,
    .mkdir    = fat32_mkdir,
    .link     = NULL,
    .unlink   = fat32_unlink,
    .rmdir    = fat32_rmdir,
    .rename   = fat32_rename,
    .readdir  = fat32_readdir,
    .release  = fat32_release
};

static bool fat32_validate_bpb(const uint8_t sec0[512], uint64_t dev_sectors,
                               struct fat32_bpb *out_bpb, uint32_t *total_clusters_out)
{
    if (sec0[510] != 0x55U || sec0[511] != 0xAAU) { return false; }
    if (sec0[0] != 0xEBU && sec0[0] != 0xE9U) { return false; }

    struct fat32_bpb bpb;
    memcpy(&bpb, sec0, sizeof(bpb));

    if (bpb.bytes_per_sector != 512U) { return false; }
    if (!is_pow2_u8(bpb.sectors_per_cluster) || bpb.sectors_per_cluster > 128U) { return false; }
    if (bpb.reserved_sectors == 0U) { return false; }
    if (bpb.num_fats == 0U || bpb.num_fats > 4U) { return false; }
    if (bpb.root_entry_count != 0U || bpb.fat_size_16 != 0U) { return false; }
    if (bpb.fat_size_32 == 0U || bpb.root_cluster < 2U) { return false; }

    uint64_t tot_sec = (bpb.total_sectors_16 != 0U)
                           ? (uint64_t)bpb.total_sectors_16
                           : (uint64_t)bpb.total_sectors_32;
    if (tot_sec == 0ULL || tot_sec > dev_sectors) { return false; }

    uint64_t data_start = (uint64_t)bpb.reserved_sectors +
                          (uint64_t)bpb.num_fats * (uint64_t)bpb.fat_size_32;
    if (data_start >= tot_sec) { return false; }

    uint64_t data_sectors = tot_sec - data_start;
    uint64_t total_clusters = data_sectors / (uint64_t)bpb.sectors_per_cluster;
    if (total_clusters < 16ULL || total_clusters > 0x0FFFFFF0ULL) { return false; }
    if ((uint64_t)bpb.root_cluster >= total_clusters + 2ULL) { return false; }

    if (out_bpb != NULL) { *out_bpb = bpb; }
    if (total_clusters_out != NULL) { *total_clusters_out = (uint32_t)total_clusters; }
    return true;
}

bool fat32_probe_label(struct blkdev *dev, char *label_out, size_t cap)
{
    if (dev == NULL || dev->sector_size != 512U || dev->sector_count < 32ULL) {
        return false;
    }
    uint8_t sec0[512];
    if (blkdev_read(dev, 0ULL, 1U, sec0) < 0) { return false; }

    struct fat32_bpb bpb;
    if (!fat32_validate_bpb(sec0, dev->sector_count, &bpb, NULL)) { return false; }

    if (label_out != NULL && cap > 0U) {
        size_t n = 11U;
        while (n > 0U && bpb.volume_label[n - 1U] == ' ') { n--; }
        if (n + 1U > cap) { n = cap - 1U; }
        memcpy(label_out, bpb.volume_label, n);
        label_out[n] = '\0';
    }
    return true;
}

struct vfs_node *fat32_mount(struct blkdev *dev)
{
    if (dev == NULL || dev->sector_size != 512U || dev->sector_count < 32ULL) {
        return NULL;
    }

    uint8_t sec0[512];
    if (blkdev_read(dev, 0ULL, 1U, sec0) < 0) { return NULL; }

    struct fat32_bpb bpb;
    uint32_t total_clusters = 0U;
    if (!fat32_validate_bpb(sec0, dev->sector_count, &bpb, &total_clusters)) {
        return NULL;
    }

    struct fat32_fs *fs = (struct fat32_fs *)kcalloc(1U, sizeof(struct fat32_fs));
    if (fs == NULL) { return NULL; }

    fs->dev                 = dev;
    fs->sectors_per_cluster = bpb.sectors_per_cluster;
    fs->cluster_size        = (uint32_t)bpb.sectors_per_cluster * 512U;
    fs->reserved_sectors    = bpb.reserved_sectors;
    fs->num_fats            = bpb.num_fats;
    fs->fat_size_sectors    = bpb.fat_size_32;
    fs->data_start_lba      = bpb.reserved_sectors + (uint32_t)bpb.num_fats * bpb.fat_size_32;
    fs->root_cluster        = bpb.root_cluster & FAT32_MASK;
    fs->total_clusters      = total_clusters;
    fs->fs_info_sector      = bpb.fs_info_sector;
    fs->alloc_hint          = 2U;

    fs->cluster_buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (fs->cluster_buf == NULL) {
        kfree(fs);
        return NULL;
    }

    struct vfs_node *root = fat32_get_vnode_locked(
        fs, NULL, 0U, 0U, 0U, fs->root_cluster, FAT32_ATTR_DIRECTORY, 0U, true
    );
    if (root == NULL) {
        kfree(fs->cluster_buf);
        kfree(fs);
        return NULL;
    }
    return root;
}
