#include <eagleos/blkdev.h>
#include <eagleos/errno.h>
#include <eagleos/string.h>

static struct blkdev *registered[BLKDEV_MAX_DEVICES];
static size_t registered_count = 0;

void blkdev_init(void)
{
    registered_count = 0;
    memset(registered, 0, sizeof(registered));
}

bool blkdev_register(struct blkdev *dev)
{
    if (dev == NULL || dev->ops == NULL || dev->name[0] == '\0' ||
        registered_count >= BLKDEV_MAX_DEVICES) {
        return false;
    }
    registered[registered_count++] = dev;
    return true;
}

size_t blkdev_count(void) { return registered_count; }

struct blkdev *blkdev_get(size_t index)
{
    return (index < registered_count) ? registered[index] : NULL;
}

struct blkdev *blkdev_find(const char *name)
{
    if (name == NULL) { return NULL; }
    for (size_t i = 0; i < registered_count; i++) {
        if (strcmp(registered[i]->name, name) == 0) {
            return registered[i];
        }
    }
    return NULL;
}

int blkdev_read(struct blkdev *dev, uint64_t lba, size_t count, void *buf)
{
    if (dev == NULL || dev->ops == NULL || dev->ops->read_sectors == NULL || buf == NULL) {
        return -EINVAL;
    }
    if (count == 0) { return 0; }
    if (lba >= dev->sector_count || (uint64_t)count > dev->sector_count - lba) {
        return -EINVAL;
    }
    return dev->ops->read_sectors(dev, lba, count, buf);
}

int blkdev_write(struct blkdev *dev, uint64_t lba, size_t count, const void *buf)
{
    if (dev == NULL || dev->ops == NULL || dev->ops->write_sectors == NULL || buf == NULL) {
        return -EINVAL;
    }
    if (dev->read_only) { return -EROFS; }
    if (count == 0) { return 0; }
    if (lba >= dev->sector_count || (uint64_t)count > dev->sector_count - lba) {
        return -EINVAL;
    }
    return dev->ops->write_sectors(dev, lba, count, buf);
}
