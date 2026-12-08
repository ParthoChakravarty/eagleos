#include <eagleos/blkdev.h>
#include <eagleos/errno.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

static struct blkdev *registered[BLKDEV_MAX_DEVICES];
static size_t registered_count = 0;
static spinlock_t blkdev_lock = SPINLOCK_INIT;

void blkdev_init(void)
{
    spinlock_init(&blkdev_lock);
    registered_count = 0;
    memset(registered, 0, sizeof(registered));
}

bool blkdev_register(struct blkdev *dev)
{
    if (dev == NULL || dev->ops == NULL || dev->name[0] == '\0') {
        return false;
    }
    uint64_t irq = spinlock_irq_save(&blkdev_lock);
    if (registered_count >= BLKDEV_MAX_DEVICES) {
        spinlock_irq_restore(&blkdev_lock, irq);
        return false;
    }
    __atomic_store_n(&dev->removed, false, __ATOMIC_RELEASE);
    registered[registered_count++] = dev;
    spinlock_irq_restore(&blkdev_lock, irq);
    return true;
}

bool blkdev_unregister(struct blkdev *dev)
{
    if (dev == NULL) { return false; }
    __atomic_store_n(&dev->removed, true, __ATOMIC_RELEASE);

    uint64_t irq = spinlock_irq_save(&blkdev_lock);
    for (size_t i = 0U; i < registered_count; i++) {
        if (registered[i] == dev) {
            for (size_t j = i; j + 1U < registered_count; j++) {
                registered[j] = registered[j + 1U];
            }
            registered[--registered_count] = NULL;
            spinlock_irq_restore(&blkdev_lock, irq);
            return true;
        }
    }
    spinlock_irq_restore(&blkdev_lock, irq);
    return false;
}

size_t blkdev_count(void)
{
    uint64_t irq = spinlock_irq_save(&blkdev_lock);
    size_t c = registered_count;
    spinlock_irq_restore(&blkdev_lock, irq);
    return c;
}

struct blkdev *blkdev_get(size_t index)
{
    uint64_t irq = spinlock_irq_save(&blkdev_lock);
    struct blkdev *d = (index < registered_count) ? registered[index] : NULL;
    spinlock_irq_restore(&blkdev_lock, irq);
    return d;
}

struct blkdev *blkdev_find(const char *name)
{
    if (name == NULL) { return NULL; }
    uint64_t irq = spinlock_irq_save(&blkdev_lock);
    for (size_t i = 0U; i < registered_count; i++) {
        if (registered[i] != NULL && strcmp(registered[i]->name, name) == 0) {
            struct blkdev *d = registered[i];
            spinlock_irq_restore(&blkdev_lock, irq);
            return d;
        }
    }
    spinlock_irq_restore(&blkdev_lock, irq);
    return NULL;
}

int blkdev_read(struct blkdev *dev, uint64_t lba, size_t count, void *buf)
{
    if (dev == NULL || dev->ops == NULL || dev->ops->read_sectors == NULL || buf == NULL) {
        return -EINVAL;
    }
    if (__atomic_load_n(&dev->removed, __ATOMIC_ACQUIRE)) {
        return -ENODEV;
    }
    if (count == 0U) { return 0; }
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
    if (__atomic_load_n(&dev->removed, __ATOMIC_ACQUIRE)) {
        return -ENODEV;
    }
    if (dev->read_only) { return -EROFS; }
    if (count == 0U) { return 0; }
    if (lba >= dev->sector_count || (uint64_t)count > dev->sector_count - lba) {
        return -EINVAL;
    }
    return dev->ops->write_sectors(dev, lba, count, buf);
}
