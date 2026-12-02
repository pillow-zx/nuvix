#ifndef _NUVIX_BLKDEV_H
#define _NUVIX_BLKDEV_H

#include <nuvix/ctypes.h>
#include <nuvix/layout.h>
#include <nuvix/list.h>
#include <nuvix/mapping.h>

#define BLK_SECTOR_SIZE 512

struct page;
struct blkdev;
struct file_operations;

struct blkio {
    uint64_t sector;
    struct page *page;
    int error;
};

#define BLKIO_INITIALIZER(sect, pg) (struct blkio){.sector = sect, .page = pg}

struct blkdev_ops {
    int (*claim)(struct blkdev *dev, unsigned int flags);
    void (*release)(struct blkdev *dev);
    void (*read)(struct blkdev *dev, struct blkio *ios, unsigned int nr);
    void (*write)(struct blkdev *dev, struct blkio *ios, unsigned int nr);
    int (*flush)(struct blkdev *dev);
};

struct blkdev {
    dev_t dev;
    struct list_head node;
    uint64_t sectors;
    const struct blkdev_ops *ops;
    const struct file_operations *fops;
    struct mapping mapping;
};

extern const struct file_operations blkdev_file_operations;

void blkdev_register(struct blkdev *dev);
struct blkdev *blkdev_find(dev_t dev);
struct blkdev *blkdev_first(void);

void blk_read(struct blkdev *dev, struct blkio *ios, unsigned int nr);
void blk_write(struct blkdev *dev, struct blkio *ios, unsigned int nr);
int blk_flush(struct blkdev *dev);

#endif /* _NUVIX_BLKDEV_H */
