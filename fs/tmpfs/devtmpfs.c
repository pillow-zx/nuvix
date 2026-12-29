#include <nuvix/blkdev.h>
#include <nuvix/chardev.h>
#include <nuvix/module.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>

#include "tmpfs.h"

static int devtmpfs_mknod(struct dentry *root, const char *name, umode_t mode,
                          dev_t dev)
{
    struct inode *dir = root->d_inode;
    struct dentry *dentry = d_alloc(root, name, strlen(name));
    int ret;

    if (IS_ERR(dentry))
        return PTR_ERR(dentry);
    ret = dir->i_ops->mknod(dir, dentry, mode, dev);
    dput(dentry);
    return ret;
}

static int devtmpfs_populate(struct dentry *root)
{
    struct chardev *cdev;
    struct blkdev *bdev;
    int ret;

    for_each_chardev (cdev) {
        ret = devtmpfs_mknod(root, cdev->name, S_IFCHR | cdev->mode, cdev->dev);
        if (ret)
            return ret;
    }
    for_each_blkdev (bdev) {
        ret = devtmpfs_mknod(root, bdev->name, S_IFBLK | 0600, bdev->dev);
        if (ret)
            return ret;
    }
    return 0;
}

static int devtmpfs_open(struct super_block *sb, unsigned int flags)
{
    int ret;

    (void)flags;
    ret = tmpfs_super_init(sb, 0755);
    if (ret)
        return ret;

    mutex_lock(&sb->s_root->d_inode->i_mutex);
    ret = devtmpfs_populate(sb->s_root);
    mutex_unlock(&sb->s_root->d_inode->i_mutex);
    if (ret) {
        dput(sb->s_root);
        tmpfs_close(sb);
    }
    return ret;
}

static struct file_system_type devtmpfs_type = {
    .name = "devtmpfs",
    .nodev = true,
    .open = devtmpfs_open,
    .close = tmpfs_close,
};

MODULE_FILESYSTEM_INIT(devtmpfs, 80);
