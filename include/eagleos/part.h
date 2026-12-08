#ifndef EAGLEOS_PART_H
#define EAGLEOS_PART_H

#include <eagleos/blkdev.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PART_MAX_ENTRIES 16U

struct part_entry {
    uint8_t  index;      /* 1-based partition number */
    uint8_t  mbr_type;   /* MBR partition type, or 0xEE for GPT */
    bool     is_gpt;
    uint64_t start_lba;
    uint64_t sector_count;
};

/* Pure MBR & GPT parsers (exposed for kernel unit testing) */
size_t part_parse_mbr(const uint8_t sector0[512], uint64_t disk_sectors,
                      struct part_entry *out, size_t max_entries, bool *is_protective_gpt);
size_t part_parse_gpt(const uint8_t hdr_lba1[512], const uint8_t *entries_buf, size_t entries_bytes,
                      uint64_t disk_sectors, struct part_entry *out, size_t max_entries);

/* Scan a single whole-disk block device or all unscanned whole-disk devices */
size_t part_scan_device(struct blkdev *parent, bool verbose);
size_t part_scan_all(bool verbose);
size_t part_remove_children(struct blkdev *parent);

#endif
