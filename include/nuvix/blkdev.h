#ifndef _NUVIX_BLKDEV_H
#define _NUVIX_BLKDEV_H

#include <nuvix/ctypes.h>
#include <nuvix/layout.h>
#include <nuvix/list.h>
#include <nuvix/mapping.h>

#define BLK_SECTOR_SIZE 512
#define BLK_RDONLY      (1U << 0)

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
    int (*claim)(struct blkdev *dev);
    void (*release)(struct blkdev *dev);
    void (*read)(struct blkdev *dev, struct blkio *ios, unsigned int nr);
    void (*write)(struct blkdev *dev, struct blkio *ios, unsigned int nr);
    int (*flush)(struct blkdev *dev);
};

struct blkdev {
    char name[16];
    dev_t dev;
    struct list_head node;
    uint64_t sectors;
    unsigned int flags;
    const struct blkdev_ops *ops;
    const struct file_operations *fops;
    struct mapping mapping;
};

static inline bool blkdev_readonly(const struct blkdev *dev)
{
    return dev->flags & BLK_RDONLY;
}

extern const struct file_operations blkdev_file_operations;

extern struct list_head blkdevs;

#define for_each_blkdev(dev) list_for_each_entry (dev, &blkdevs, node)

unsigned long blkdev_pages(void);
void blkdev_register(struct blkdev *dev);
struct blkdev *blkdev_find(dev_t dev);

void blk_read(struct blkdev *dev, struct blkio *ios, unsigned int nr);
void blk_write(struct blkdev *dev, struct blkio *ios, unsigned int nr);
int blk_flush(struct blkdev *dev);

#endif /* _NUVIX_BLKDEV_H */
