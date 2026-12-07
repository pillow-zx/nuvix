#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/string.h>

#include "tmpfs.h"

static const char tmpfs_zero_page[PAGE_SIZE];

static void tmpfs_mapping_read(struct cache_page *const *pages, unsigned int nr)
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

const struct mapping_ops tmpfs_mapping_operations = {
    .read = tmpfs_mapping_read,
};

static ssize_t tmpfs_file_read(struct kiocb *iocb, struct kiov *iov)
{
    struct inode *inode = iocb->file->f_path.dentry->d_inode;
    loff_t pos = iocb->pos;
    size_t done = 0;
    int ret = 0;

    if (pos < 0)
        return -EINVAL;
    while (iov->count) {
        struct cache_page *cp __free(cache_page) = NULL;
        size_t off = (size_t)(pos % PAGE_SIZE);
        size_t want;
        size_t count;

        mutex_lock(&inode->mutex);
        if (pos >= inode->i_size) {
            mutex_unlock(&inode->mutex);
            break;
        }
        want = MIN((size_t)PAGE_SIZE - off,
                   MIN(iov->count, (size_t)(inode->i_size - pos)));
        cp = mapping_find_get(&inode->i_mapping, (uint64_t)pos / PAGE_SIZE);
        mutex_unlock(&inode->mutex);

        if (IS_ERR(cp)) {
            ret = PTR_ERR(move(cp));
            break;
        }
        if (cp)
            count = copy_to_kiov((const char *)mapping_data(cp) + off, want,
                                 iov);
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

static ssize_t tmpfs_file_write_page(struct inode *inode, loff_t pos,
                                     struct kiov *iov, size_t len)
{
    struct tmpfs_sb *tsb = tmpfs_sb(inode->i_sb);
    struct cache_page *cp __free(cache_page) = NULL;
    uint64_t idx = (uint64_t)pos / PAGE_SIZE;
    size_t off = (size_t)(pos % PAGE_SIZE);
    uint64_t old_blocks;
    size_t copied = 0;
    int ret = 0;

    mutex_lock(&inode->mutex);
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

        if (end > inode->i_size)
            inode->i_size = end;
    } else if (inode->i_blocks != old_blocks) {
        size_t purged;

        mapping_put(move(cp));
        purged = mapping_purge(&inode->i_mapping, idx, idx + 1);
        inode->i_blocks -= (uint64_t)purged * (PAGE_SIZE / 512);
        tmpfs_uncharge_blocks(tsb, purged);
    }
out:
    mutex_unlock(&inode->mutex);
    return ret ? ret : (ssize_t)copied;
}

static ssize_t tmpfs_file_write(struct kiocb *iocb, struct kiov *iov)
{
    struct inode *inode = iocb->file->f_path.dentry->d_inode;
    struct tmpfs_inode *ti = tmpfs_i(inode);
    loff_t pos = iocb->pos;
    size_t done = 0;
    int ret = 0;

    if (!iov->count)
        return 0;
    mutex_lock(&ti->wlock);
    if (iocb->flags & IOCB_APPEND) {
        mutex_lock(&inode->mutex);
        pos = inode->i_size;
        mutex_unlock(&inode->mutex);
    }
    if (pos < 0) {
        ret = -EINVAL;
        goto out;
    }
    while (iov->count) {
        size_t nr =
            MIN((size_t)PAGE_SIZE - (size_t)(pos % PAGE_SIZE), iov->count);
        ssize_t copied = tmpfs_file_write_page(inode, pos, iov, nr);

        if (copied < 0) {
            ret = (int)copied;
            break;
        }
        if (!copied) {
            if (faultin_kiov_readable(iov, nr) == nr) {
                ret = -EFAULT;
                break;
            }
            continue;
        }
        done += copied;
        pos += copied;
        iocb->pos = pos;
    }
out:
    mutex_unlock(&ti->wlock);
    return done ? (ssize_t)done : ret;
}

const struct file_operations tmpfs_file_operations = {
    .llseek = generic_llseek,
    .read = tmpfs_file_read,
    .write = tmpfs_file_write,
    .fsync = noop_fsync,
};
