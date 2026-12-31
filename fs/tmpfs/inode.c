#include <nuvix/assert.h>
#include <nuvix/chardev.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/string.h>

#include "tmpfs.h"

struct inode *tmpfs_new_inode(struct super_block *sb, umode_t mode, dev_t dev)
{
    struct tmpfs_sb *tsb = tmpfs_sb(sb);
    struct inode *inode;
    uint64_t ino;

    mutex_lock(&tsb->mutex);
    if (tsb->used_inodes >= tsb->max_inodes) {
        mutex_unlock(&tsb->mutex);
        return ERR_PTR(-ENOSPC);
    }
    tsb->used_inodes++;
    ino = tsb->next_ino++;
    mutex_unlock(&tsb->mutex);

    inode = i_alloc(sb);
    if (!inode) {
        mutex_lock(&tsb->mutex);
        tsb->used_inodes--;
        mutex_unlock(&tsb->mutex);
        return ERR_PTR(-ENOMEM);
    }

    inode->i_ino = ino;
    inode->i_mode = mode;
    inode_update(inode, ATTR_ATIME | ATTR_MTIME | ATTR_CTIME);
    inode->i_nlink = 1;
    if (S_ISREG(mode)) {
        inode->i_ops = &tmpfs_file_inode_operations;
        inode->i_fops = &tmpfs_file_operations;
        mapping_init(&inode->i_mapping, &tmpfs_mapping_operations,
                     &inode->i_mutex, MAPPING_UNEVICTABLE);
    } else if (S_ISDIR(mode)) {
        INIT_LIST_HEAD(&tmpfs_i(inode)->dir.entries);
        inode->i_ops = &tmpfs_dir_inode_operations;
        inode->i_fops = &tmpfs_dir_operations;
    } else if (S_ISLNK(mode)) {
        inode->i_ops = &tmpfs_symlink_inode_operations;
    } else if (S_ISCHR(mode)) {
        inode->i_ops = &tmpfs_file_inode_operations;
        chardev_init(inode, dev);
    } else if (S_ISBLK(mode)) {
        inode->i_ops = &tmpfs_file_inode_operations;
        inode->i_rdev = dev;
    } else {
        inode->i_ops = &tmpfs_file_inode_operations;
    }
    return inode;
}

static int tmpfs_setsize(struct inode *inode, loff_t nsize)
{
    struct tmpfs_sb *tsb = tmpfs_sb(inode->i_sb);
    loff_t oldsize = inode->i_size;
    loff_t tail = MIN(oldsize, nsize);
    size_t tail_off = (size_t)(tail % PAGE_SIZE);

    assert_mutex_locked(&inode->i_mutex);

    if (tail_off) {
        struct cache_page *cp __free(cache_page) =
            mapping_find_get(&inode->i_mapping, (uint64_t)tail / PAGE_SIZE);

        if (IS_ERR(cp))
            return PTR_ERR(move(cp));
        if (cp) {
            mutex_lock(&cp->mutex);
            memset((char *)mapping_data(cp) + tail_off, 0,
                   PAGE_SIZE - tail_off);
            mutex_unlock(&cp->mutex);
        }
    }

    if (nsize < oldsize) {
        uint64_t first = DIV_ROUND_UP((uint64_t)nsize, PAGE_SIZE);
        size_t purged =
            mapping_purge(&inode->i_mapping, RANGE_INIT(first, UINT64_MAX));
        uint64_t sectors = (uint64_t)purged * (PAGE_SIZE / 512);

        WARN(inode->i_blocks < sectors, "tmpfs i_blocks underflow\n");
        inode->i_blocks =
            inode->i_blocks > sectors ? inode->i_blocks - sectors : 0;
        tmpfs_uncharge_blocks(tsb, purged);
    }

    inode->i_size = nsize;
    return 0;
}

int tmpfs_setattr(struct inode *inode, const struct iattr *attr)
{
    assert_mutex_locked(&inode->i_mutex);
    if (attr->ia_valid & ATTR_SIZE) {
        int ret = tmpfs_setsize(inode, attr->ia_size);

        if (ret)
            return ret;
    }
    inode_apply_attr(inode, attr);
    return 0;
}

const struct inode_operations tmpfs_file_inode_operations = {
    .getattr = simple_getattr,
    .setattr = tmpfs_setattr,
};
