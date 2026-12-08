/*
 * EagleOS v0.13.0 Phase 13.3 — MBR & GPT Partition Table Scanner & Slice Driver
 * Scans whole-disk block devices (/dev/sda, /dev/usb0, etc.) for GPT or MBR
 * partition tables and registers child blkdev slices (/dev/sda1, /dev/usb0p1, ...).
 */
#include <eagleos/part.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PART_MAX_SLICES 32U

struct part_slice {
    bool in_use;
    struct blkdev dev;
    struct blkdev *parent;
    uint64_t start_lba;
};

static struct part_slice slice_pool[PART_MAX_SLICES];

static struct part_slice *alloc_slice(void)
{
    for (size_t i = 0U; i < PART_MAX_SLICES; i++) {
        if (!slice_pool[i].in_use) {
            memset(&slice_pool[i], 0, sizeof(slice_pool[i]));
            slice_pool[i].in_use = true;
            return &slice_pool[i];
        }
    }
    return NULL;
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4U) << 32);
}

size_t part_parse_mbr(const uint8_t sector0[512], uint64_t disk_sectors,
                      struct part_entry *out, size_t max_entries, bool *is_protective_gpt)
{
    if (is_protective_gpt != NULL) { *is_protective_gpt = false; }
    if (sector0 == NULL || out == NULL || max_entries == 0U || disk_sectors < 2ULL) {
        return 0U;
    }
    if (sector0[510] != 0x55U || sector0[511] != 0xAAU) {
        return 0U;
    }

    size_t count = 0U;
    for (uint8_t i = 0U; i < 4U; i++) {
        const uint8_t *e = sector0 + 446U + (size_t)i * 16U;
        uint8_t ptype = e[4];
        uint32_t start = rd_le32(e + 8U);
        uint32_t length = rd_le32(e + 12U);

        if (ptype == 0x00U || length == 0U) { continue; }
        if (ptype == 0xEEU) {
            if (is_protective_gpt != NULL) { *is_protective_gpt = true; }
            return 0U;
        }
        if (ptype == 0x05U || ptype == 0x0FU) { continue; }
        if (start == 0U || (uint64_t)start >= disk_sectors ||
            (uint64_t)length > disk_sectors - (uint64_t)start) {
            continue;
        }
        if (count < max_entries) {
            out[count].index        = (uint8_t)(i + 1U);
            out[count].mbr_type     = ptype;
            out[count].is_gpt       = false;
            out[count].start_lba    = (uint64_t)start;
            out[count].sector_count = (uint64_t)length;
            count++;
        }
    }
    return count;
}

static bool guid_is_zero(const uint8_t guid[16])
{
    for (size_t i = 0U; i < 16U; i++) {
        if (guid[i] != 0U) { return false; }
    }
    return true;
}

size_t part_parse_gpt(const uint8_t hdr_lba1[512], const uint8_t *entries_buf, size_t entries_bytes,
                      uint64_t disk_sectors, struct part_entry *out, size_t max_entries)
{
    if (hdr_lba1 == NULL || entries_buf == NULL || out == NULL || max_entries == 0U) {
        return 0U;
    }
    if (rd_le64(hdr_lba1) != 0x5452415020494645ULL) {
        return 0U;
    }
    uint32_t hdr_size = rd_le32(hdr_lba1 + 12U);
    uint32_t num_entries = rd_le32(hdr_lba1 + 80U);
    uint32_t ent_size = rd_le32(hdr_lba1 + 84U);
    if (hdr_size < 92U || ent_size < 128U || ent_size > 512U || num_entries == 0U) {
        return 0U;
    }
    if (num_entries > 128U) { num_entries = 128U; }

    size_t count = 0U;
    for (uint32_t i = 0U; i < num_entries && count < max_entries; i++) {
        size_t off = (size_t)i * (size_t)ent_size;
        if (off + 128U > entries_bytes) { break; }
        const uint8_t *e = entries_buf + off;
        if (guid_is_zero(e)) { continue; }

        uint64_t first_lba = rd_le64(e + 32U);
        uint64_t last_lba  = rd_le64(e + 40U);
        if (first_lba == 0ULL || last_lba < first_lba || last_lba >= disk_sectors) {
            continue;
        }
        uint64_t length = last_lba - first_lba + 1ULL;
        out[count].index        = (uint8_t)(i + 1U);
        out[count].mbr_type     = 0xEEU;
        out[count].is_gpt       = true;
        out[count].start_lba    = first_lba;
        out[count].sector_count = length;
        count++;
    }
    return count;
}

static int slice_read_sectors(struct blkdev *dev, uint64_t lba, size_t count, void *buf)
{
    if (dev == NULL || dev->driver_data == NULL) { return -EINVAL; }
    struct part_slice *sl = (struct part_slice *)dev->driver_data;
    return blkdev_read(sl->parent, sl->start_lba + lba, count, buf);
}

static int slice_write_sectors(struct blkdev *dev, uint64_t lba, size_t count, const void *buf)
{
    if (dev == NULL || dev->driver_data == NULL) { return -EINVAL; }
    struct part_slice *sl = (struct part_slice *)dev->driver_data;
    return blkdev_write(sl->parent, sl->start_lba + lba, count, buf);
}

static const struct blkdev_ops slice_ops = {
    .read_sectors  = slice_read_sectors,
    .write_sectors = slice_write_sectors
};

static void format_part_name(const char *parent_name, uint8_t part_num, char out[BLKDEV_NAME_MAX])
{
    size_t len = strlen(parent_name);
    bool ends_digit = (len > 0U && parent_name[len - 1U] >= '0' && parent_name[len - 1U] <= '9');

    size_t pos = 0U;
    for (size_t i = 0U; i < len && pos + 4U < BLKDEV_NAME_MAX; i++) {
        out[pos++] = parent_name[i];
    }
    if (ends_digit && pos + 3U < BLKDEV_NAME_MAX) {
        out[pos++] = 'p';
    }
    if (part_num >= 10U && pos + 2U < BLKDEV_NAME_MAX) {
        out[pos++] = (char)('0' + (part_num / 10U));
    }
    if (pos + 1U < BLKDEV_NAME_MAX) {
        out[pos++] = (char)('0' + (part_num % 10U));
    }
    out[pos] = '\0';
}

static void part_log(bool verbose, const char *s)
{
    if (verbose) { console_write(s); }
    else { serial_write(s); }
}

size_t part_scan_device(struct blkdev *parent, bool verbose)
{
    if (parent == NULL || parent->is_partition || parent->part_scanned ||
        parent->sector_size != 512U || parent->sector_count < 4ULL) {
        return 0U;
    }
    parent->part_scanned = true;

    uint8_t sec0[512];
    if (blkdev_read(parent, 0ULL, 1U, sec0) < 0) {
        return 0U;
    }

    struct part_entry entries[PART_MAX_ENTRIES];
    bool is_gpt = false;
    size_t nparts = part_parse_mbr(sec0, parent->sector_count, entries, PART_MAX_ENTRIES, &is_gpt);

    if (is_gpt && parent->sector_count >= 34ULL) {
        uint8_t hdr[512];
        if (blkdev_read(parent, 1ULL, 1U, hdr) == 0 &&
            rd_le64(hdr) == 0x5452415020494645ULL) {
            uint64_t ent_lba  = rd_le64(hdr + 72U);
            uint32_t num_ents = rd_le32(hdr + 80U);
            uint32_t ent_sz   = rd_le32(hdr + 84U);
            if (num_ents > 64U) { num_ents = 64U; }
            if (ent_sz >= 128U && ent_sz <= 512U && num_ents > 0U && ent_lba >= 2ULL) {
                size_t total_bytes = (size_t)num_ents * (size_t)ent_sz;
                size_t secs = (total_bytes + 511U) / 512U;
                if (secs > 32U) { secs = 32U; }
                if (ent_lba + (uint64_t)secs <= parent->sector_count) {
                    uint8_t *ebuf = (uint8_t *)kmalloc(secs * 512U);
                    if (ebuf != NULL) {
                        if (blkdev_read(parent, ent_lba, secs, ebuf) == 0) {
                            nparts = part_parse_gpt(hdr, ebuf, secs * 512U,
                                                    parent->sector_count, entries, PART_MAX_ENTRIES);
                        }
                        kfree(ebuf);
                    }
                }
            }
        }
    }

    size_t registered = 0U;
    for (size_t i = 0U; i < nparts; i++) {
        struct part_slice *sl = alloc_slice();
        if (sl == NULL) { break; }
        sl->parent = parent;
        sl->start_lba = entries[i].start_lba;

        format_part_name(parent->name, entries[i].index, sl->dev.name);
        sl->dev.sector_count = entries[i].sector_count;
        sl->dev.sector_size  = parent->sector_size;
        sl->dev.read_only    = parent->read_only;
        sl->dev.is_partition = true;
        sl->dev.part_scanned = true;
        sl->dev.ops          = &slice_ops;
        sl->dev.driver_data  = sl;

        if (blkdev_register(&sl->dev)) {
            part_log(verbose, "  [part] Registered /dev/");
            part_log(verbose, sl->dev.name);
            part_log(verbose, entries[i].is_gpt ? " (GPT)\n" : " (MBR)\n");
            registered++;
        } else {
            sl->in_use = false;
        }
    }

    return registered;
}

size_t part_scan_all(bool verbose)
{
    size_t initial = blkdev_count();
    size_t total_added = 0U;
    for (size_t i = 0U; i < initial; i++) {
        struct blkdev *dev = blkdev_get(i);
        if (dev != NULL && !dev->is_partition && !dev->part_scanned) {
            total_added += part_scan_device(dev, verbose);
        }
    }
    return total_added;
}

size_t part_remove_children(struct blkdev *parent)
{
    if (parent == NULL) { return 0U; }
    size_t removed = 0U;
    for (size_t i = 0U; i < PART_MAX_SLICES; i++) {
        if (slice_pool[i].in_use && slice_pool[i].parent == parent) {
            (void)blkdev_unregister(&slice_pool[i].dev);
            slice_pool[i].parent = NULL;
            slice_pool[i].in_use = false;
            removed++;
        }
    }
    return removed;
}
