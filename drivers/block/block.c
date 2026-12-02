#include <nuvix/assert.h>
#include <nuvix/blkdev.h>
#include <nuvix/errno.h>
#include <nuvix/fs.h>

static LIST_HEAD(blkdevs);

static void blk_read_pages(struct cache_page *const *pages, unsigned int nr)
{
    struct blkdev *dev =
        container_of(pages[0]->mapping, struct blkdev, mapping);
    const uint64_t sectors_per_page = PAGE_SIZE / BLK_SECTOR_SIZE;
    struct blkio ios[MAPPING_READ_MAX];
    struct cache_page *targets[MAPPING_READ_MAX];
    unsigned int count = 0;

    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];

        if (cp->index > UINT64_MAX / sectors_per_page) {
            cp->error = -EINVAL;
            continue;
        }
        ios[count] = BLKIO_INITIALIZER(cp->index * sectors_per_page, cp->page);
        targets[count++] = cp;
    }
    blk_read(dev, ios, count);
    for (unsigned int i = 0; i < count; ++i)
        targets[i]->error = ios[i].error;
}

static void blk_write_pages(struct cache_page *const *pages, unsigned int nr,
                            int *errors)
{
    struct blkdev *dev =
        container_of(pages[0]->mapping, struct blkdev, mapping);
    const uint64_t sectors_per_page = PAGE_SIZE / BLK_SECTOR_SIZE;
    struct blkio ios[MAPPING_WRITE_MAX];
    unsigned int targets[MAPPING_WRITE_MAX];
    unsigned int count = 0;

    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];

        if (cp->index > UINT64_MAX / sectors_per_page) {
            errors[i] = -EINVAL;
            continue;
        }
        ios[count] = BLKIO_INITIALIZER(cp->index * sectors_per_page, cp->page);
        targets[count++] = i;
    }
    blk_write(dev, ios, count);
    for (unsigned int i = 0; i < count; ++i)
        errors[targets[i]] = ios[i].error;
}

static const struct mapping_ops blk_mapping_ops = {
    .read_pages = blk_read_pages,
    .write_pages = blk_write_pages,
};

struct blkdev *blkdev_first(void)
{
    if (list_empty(&blkdevs))
        return NULL;
    return list_first_entry(&blkdevs, struct blkdev, node);
}

struct blkdev *blkdev_find(dev_t dev)
{
    struct blkdev *entry;

    list_for_each_entry (entry, &blkdevs, node)
        if (entry->dev == dev)
            return entry;
    return NULL;
}

void blkdev_register(struct blkdev *dev)
{
    Assert(!blkdev_find(dev->dev), "duplicate block device number\n");
    dev->mapping = (struct mapping){.m_ops = &blk_mapping_ops};
    list_add_tail(&dev->node, &blkdevs);
}

static int blkdev_file_open(struct file *file)
{
    struct blkdev *dev = blkdev_find(file->f_inode->i_rdev);

    if (!dev)
        return -ENXIO;
    if (!dev->fops)
        return -EOPNOTSUPP;
    file->f_ops = dev->fops;
    file->f_private = dev;
    return file->f_ops->open ? file->f_ops->open(file) : 0;
}

const struct file_operations blkdev_file_operations = {
    .open = blkdev_file_open,
};

void blk_read(struct blkdev *dev, struct blkio *ios, unsigned int nr)
{
    unsigned int start = 0;

    if (!dev) {
        for (unsigned int i = 0; i < nr; ++i)
            ios[i].error = -ENODEV;
        return;
    }

    for (unsigned int i = 0; i < nr; ++i) {
        uint64_t sector = ios[i].sector;

        if (ios[i].page && sector < dev->sectors &&
            PAGE_SIZE / BLK_SECTOR_SIZE <= dev->sectors - sector)
            continue;
        ios[i].error = -EINVAL;
        if (i != start)
            dev->ops->read(dev, ios + start, i - start);
        start = i + 1;
    }
    if (start < nr)
        dev->ops->read(dev, ios + start, nr - start);
}

void blk_write(struct blkdev *dev, struct blkio *ios, unsigned int nr)
{
    unsigned int start = 0;

    if (!dev) {
        for (unsigned int i = 0; i < nr; ++i)
            ios[i].error = -ENODEV;
        return;
    }

    for (unsigned int i = 0; i < nr; ++i) {
        uint64_t sector = ios[i].sector;

        if (ios[i].page && sector < dev->sectors &&
            PAGE_SIZE / BLK_SECTOR_SIZE <= dev->sectors - sector)
            continue;
        ios[i].error = -EINVAL;
        if (i != start)
            dev->ops->write(dev, ios + start, i - start);
        start = i + 1;
    }
    if (start < nr)
        dev->ops->write(dev, ios + start, nr - start);
}

int blk_flush(struct blkdev *dev)
{
    return dev ? dev->ops->flush(dev) : -ENODEV;
}
