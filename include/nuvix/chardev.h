#ifndef _NUVIX_CHARDEV_H
#define _NUVIX_CHARDEV_H

#include <nuvix/device.h>

struct file;
struct file_operations;
struct inode;

struct chardev {
    struct list_head node;
    const char *name;
    umode_t mode;
    dev_t dev;
    const struct file_operations *fops;
    void *private;
};

#define CHARDEV_INIT(label, perm, device, ops, priv)                           \
    (struct chardev)                                                           \
    {                                                                          \
        .name = label, .mode = perm, .dev = device, .fops = ops,               \
        .private = priv                                                        \
    }

extern struct list_head chardevs;

#define for_each_chardev(dev) list_for_each_entry (dev, &chardevs, node)

void chardev_register(struct chardev *dev);

void chardev_init(struct inode *inode, dev_t dev);

int chardev_open(dev_t dev, struct file *file);

#endif /* _NUVIX_CHARDEV_H */
