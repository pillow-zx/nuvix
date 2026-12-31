#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/string.h>

#include "tmpfs.h"

static const char tmpfs_zero_page[PAGE_SIZE];

static void tmpfs_read(struct cache_page *const *pages, unsigned int nr)
{
    struct inode *inode =
        container_of(pages[0]->mapping, struct inode, i_mapping);
    struct tmpfs_sb *tsb = tmpfs_sb(inode->i_sb);

    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];
        int ret = tmpfs_charge_blocks(tsb, 1);

        if (ret) {
            cp->error = ret;
            continue;
        }
        memset(mapping_data(cp), 0, PAGE_SIZE);
        inode->i_blocks += PAGE_SIZE / 512;
        cp->error = 0;
    }
}

static ssize_t tmpfs_commit(struct mapping *m, loff_t pos, struct kiov *iov,
                            size_t len)
{
    struct inode *inode = container_of(m, struct inode, i_mapping);
    struct tmpfs_sb *tsb = tmpfs_sb(inode->i_sb);
    struct cache_page *cp __free(cache_page) = NULL;
    uint64_t idx = (uint64_t)pos / PAGE_SIZE;
    size_t off = (size_t)(pos % PAGE_SIZE);
    uint64_t old_blocks;
    size_t copied = 0;
    int ret = 0;

    mutex_lock(&inode->i_mutex);
    old_blocks = inode->i_blocks;
    mapping_get(&inode->i_mapping, idx, 1, &cp);
    if (IS_ERR(cp)) {
        ret = PTR_ERR(move(cp));
        goto out;
    }

    mutex_lock(&cp->mutex);
    copied = copy_from_kiov_nofault((char *)mapping_data(cp) + off, len, iov);
    mutex_unlock(&cp->mutex);

    if (copied) {
        loff_t end = pos + (loff_t)copied;

        inode_update(inode, ATTR_MTIME | ATTR_CTIME);
        if (end > inode->i_size)
            inode->i_size = end;
    } else if (inode->i_blocks != old_blocks) {
        size_t purged;

        mapping_put(move(cp));
        purged = mapping_purge(&inode->i_mapping, RANGE_INIT(idx, idx + 1));
        inode->i_blocks -= (uint64_t)purged * (PAGE_SIZE / 512);
        tmpfs_uncharge_blocks(tsb, purged);
    }
out:
    mutex_unlock(&inode->i_mutex);
    return ret ? ret : (ssize_t)copied;
}

static int tmpfs_mkwrite(struct mapping *m, uint64_t index)
{
    struct inode *inode = container_of(m, struct inode, i_mapping);

    (void)index;
    inode_update(inode, ATTR_MTIME | ATTR_CTIME);
    return 0;
}

const struct mapping_operations tmpfs_mapping_operations = {
    .mkwrite = tmpfs_mkwrite,
    .read = tmpfs_read,
    .commit = tmpfs_commit,
};

static ssize_t tmpfs_file_read(struct kiocb *iocb, struct kiov *iov)
{
    struct inode *inode = iocb->file->f_path.dentry->d_inode;
    loff_t pos = iocb->pos;
    size_t done = 0;
    int ret = 0;

    while (iov->count) {
        struct cache_page *cp __free(cache_page) = NULL;
        size_t off = (size_t)(pos % PAGE_SIZE);
        size_t want;
        size_t count;

        mutex_lock(&inode->i_mutex);
        if (pos >= inode->i_size) {
            mutex_unlock(&inode->i_mutex);
            break;
        }
        want = MIN(PAGE_SIZE - off,
                   MIN_T(size_t, iov->count, inode->i_size - pos));
        cp = mapping_find_get(&inode->i_mapping, (uint64_t)pos / PAGE_SIZE);
        mutex_unlock(&inode->i_mutex);

        if (IS_ERR(cp)) {
            ret = PTR_ERR(move(cp));
            break;
        }
        if (cp)
            count =
                copy_to_kiov((const char *)mapping_data(cp) + off, want, iov);
        else
            count = copy_to_kiov(tmpfs_zero_page, want, iov);

        done += count;
        pos += count;
        iocb->pos = pos;
        if (count != want) {
            ret = -EFAULT;
            break;
        }
    }
    return done ? (ssize_t)done : ret;
}

const struct file_operations tmpfs_file_operations = {
    .llseek = generic_llseek,
    .read = tmpfs_file_read,
    .write = generic_file_write,
    .fsync = noop_fsync,
};
