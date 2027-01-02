#include <nuvix/assert.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/page.h>
#include <nuvix/alloc.h>
#include <nuvix/vfs.h>
#include <nuvix/vmstat.h>

#include "tmpfs.h"

int tmpfs_charge_blocks(struct tmpfs_sb *tsb, uint64_t nr)
{
    int ret = 0;

    mutex_lock(&tsb->mutex);
    if (nr > tsb->max_blocks - tsb->used_blocks) {
        ret = -ENOSPC;
    } else {
        tsb->used_blocks += nr;
        vmstat_add(VMSTAT_TMPFS, (long)nr);
    }
    mutex_unlock(&tsb->mutex);
    return ret;
}

void tmpfs_uncharge_blocks(struct tmpfs_sb *tsb, uint64_t nr)
{
    if (!nr)
        return;
    mutex_lock(&tsb->mutex);
    if (WARN(tsb->used_blocks < nr, "tmpfs block accounting underflow\n"))
        nr = tsb->used_blocks;
    tsb->used_blocks -= nr;
    vmstat_add(VMSTAT_TMPFS, -(long)nr);
    mutex_unlock(&tsb->mutex);
}

static int tmpfs_statfs(struct super_block *sb, struct statfs *buf)
{
    struct tmpfs_sb *tsb = tmpfs_sb(sb);

    mutex_lock(&tsb->mutex);
    buf->f_type = sb->s_magic;
    buf->f_bsize = PAGE_SIZE;
    buf->f_blocks = tsb->max_blocks;
    buf->f_bfree = tsb->max_blocks - tsb->used_blocks;
    buf->f_bavail = buf->f_bfree;
    buf->f_files = tsb->max_inodes;
    buf->f_ffree = tsb->max_inodes - tsb->used_inodes;
    buf->f_namelen = VFS_NAME_MAX;
    buf->f_frsize = PAGE_SIZE;
    mutex_unlock(&tsb->mutex);
    return 0;
}

static struct inode *tmpfs_alloc_inode(struct super_block *sb)
{
    struct tmpfs_inode *ti = kmalloc(sizeof(*ti), ALLOC_WAIT | ALLOC_ZERO);

    (void)sb;
    if (!ti)
        return NULL;
    return &ti->vfs_inode;
}

static void tmpfs_destroy_inode(struct inode *inode)
{
    struct tmpfs_inode *ti = tmpfs_i(inode);
    struct tmpfs_sb *tsb = tmpfs_sb(inode->i_sb);

    if (S_ISREG(inode->i_mode)) {
        size_t purged;

        mutex_lock(&inode->i_mutex);
        purged = mapping_purge(&inode->i_mapping, RANGE_ALL);
        mutex_unlock(&inode->i_mutex);
        tmpfs_uncharge_blocks(tsb, purged);
    } else if (S_ISDIR(inode->i_mode)) {
        tmpfs_free_dir_entries(inode);
    } else if (S_ISLNK(inode->i_mode)) {
        kfree(ti->target);
    }

    if (!WARN(!inode->i_ino, "tmpfs inode without ino\n")) {
        mutex_lock(&tsb->mutex);
        if (!WARN(!tsb->used_inodes, "tmpfs inode accounting underflow\n"))
            tsb->used_inodes--;
        mutex_unlock(&tsb->mutex);
    }
    kfree(ti);
}

const struct super_operations tmpfs_super_operations = {
    .alloc_inode = tmpfs_alloc_inode,
    .destroy_inode = tmpfs_destroy_inode,
    .statfs = tmpfs_statfs,
};

int tmpfs_super_init(struct super_block *sb, umode_t mode)
{
    struct tmpfs_sb *tsb __free(kfree) =
        kmalloc(sizeof(*tsb), ALLOC_WAIT | ALLOC_ZERO);
    struct inode *root_inode __free(iput) = NULL;
    struct dentry *root;
    uint64_t half;

    if (!tsb)
        return -ENOMEM;

    half = MAX((uint64_t)managed_pages() / 2, (uint64_t)1);
    mutex_init(&tsb->mutex);
    tsb->next_ino = 1;
    tsb->max_blocks = half;
    tsb->max_inodes = half;

    sb->s_magic = TMPFS_MAGIC;
    sb->s_time_min = -INT64_MAX - 1;
    sb->s_time_max = INT64_MAX;
    sb->s_time_gran = 1;
    sb->s_private = tsb;
    sb->s_ops = &tmpfs_super_operations;

    root_inode = tmpfs_new_inode(sb, S_IFDIR | mode, 0);
    if (IS_ERR(root_inode)) {
        sb->s_private = NULL;
        return PTR_ERR(move(root_inode));
    }
    root_inode->i_nlink = 2;
    tmpfs_i(root_inode)->dir.parent = root_inode;

    root = d_alloc(NULL, "/", 1);
    if (IS_ERR(root))
        return PTR_ERR(root);

    root->d_inode = move(root_inode);
    sb->s_root = root;
    keep(tsb);
    return 0;
}

static int tmpfs_open(struct super_block *sb, unsigned int flags)
{
    (void)flags;
    return tmpfs_super_init(sb, 0777);
}

void tmpfs_close(struct super_block *sb)
{
    kfree(tmpfs_sb(sb));
}

static struct file_system_type tmpfs_type = {
    .name = "tmpfs",
    .nodev = true,
    .open = tmpfs_open,
    .close = tmpfs_close,
};

MODULE_FILESYSTEM_INIT(tmpfs);
