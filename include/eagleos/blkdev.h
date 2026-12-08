#ifndef EAGLEOS_BLKDEV_H
#define EAGLEOS_BLKDEV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BLKDEV_SECTOR_SIZE 512U
#define BLKDEV_MAX_DEVICES 32U
#define BLKDEV_NAME_MAX    16U

struct blkdev;

struct blkdev_ops {
    int (*read_sectors)(struct blkdev *dev, uint64_t lba, size_t count, void *buf);
    int (*write_sectors)(struct blkdev *dev, uint64_t lba, size_t count, const void *buf);
};

struct blkdev {
    char name[BLKDEV_NAME_MAX];
    uint64_t sector_count;
    uint32_t sector_size;
    bool read_only;
    bool is_partition;
    bool part_scanned;
    volatile bool removed;
    const struct blkdev_ops *ops;
    void *driver_data;
};

void blkdev_init(void);
bool blkdev_register(struct blkdev *dev);
bool blkdev_unregister(struct blkdev *dev);
size_t blkdev_count(void);
struct blkdev *blkdev_get(size_t index);
struct blkdev *blkdev_find(const char *name);

int blkdev_read(struct blkdev *dev, uint64_t lba, size_t count, void *buf);
int blkdev_write(struct blkdev *dev, uint64_t lba, size_t count, const void *buf);

#endif
