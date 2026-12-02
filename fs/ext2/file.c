#include <nuvix/blkdev.h>
#include <nuvix/errno.h>
#include <nuvix/fs.h>
#include <nuvix/math.h>
#include <nuvix/page.h>
#include <nuvix/string.h>

#include "ext2.h"

static void ext2_read_pages(struct cache_page *const *pages, unsigned int nr)
{
    struct inode *inode =
        container_of(pages[0]->mapping, struct inode, i_mapping);
    struct super_block *sb = inode->i_sb;
    struct ext2_sb_info *sbi = ext2_sb_info(sb);
    struct blkio ios[MAPPING_READ_MAX];
    struct cache_page *targets[MAPPING_READ_MAX];
    unsigned int count = 0;

    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];
        uint32_t blk;

        cp->error = ext2_bmap(inode, (uint32_t)cp->index, &blk);
        if (cp->error)
            continue;
        if (!blk) {
            memset(mapping_data(cp), 0, PAGE_SIZE);
            continue;
        }
        if (blk >= sbi->s_es->s_blocks_count) {
            cp->error = -EIO;
            continue;
        }
        ios[count] = BLKIO_INITIALIZER(
            (uint64_t)blk * PAGE_SIZE / BLK_SECTOR_SIZE, cp->page);
        targets[count++] = cp;
    }
    blk_read(sb->s_bdev, ios, count);
    for (unsigned int i = 0; i < count; ++i) {
        struct cache_page *cp = targets[i];
        uint64_t off = cp->index * PAGE_SIZE;
        size_t len = MIN((uint64_t)inode->i_size - off, (uint64_t)PAGE_SIZE);

        cp->error = ios[i].error;
        if (!cp->error)
            memset((char *)mapping_data(cp) + len, 0, PAGE_SIZE - len);
    }
}

static void ext2_write_pages(struct cache_page *const *pages, unsigned int nr,
                             int *errors)
{
    struct inode *inode =
        container_of(pages[0]->mapping, struct inode, i_mapping);
    struct super_block *sb = inode->i_sb;
    struct ext2_sb_info *sbi = ext2_sb_info(sb);
    struct blkio ios[MAPPING_WRITE_MAX];
    unsigned int targets[MAPPING_WRITE_MAX];
    unsigned int count = 0;

    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];
        uint32_t blk;

        errors[i] = ext2_bmap(inode, (uint32_t)cp->index, &blk);
        if (errors[i])
            continue;
        if (!blk || blk < sbi->s_es->s_first_data_block ||
            blk >= sbi->s_es->s_blocks_count) {
            errors[i] = -EIO;
            continue;
        }
        ios[count] = BLKIO_INITIALIZER(
            (uint64_t)blk * PAGE_SIZE / BLK_SECTOR_SIZE, cp->page);
        targets[count++] = i;
    }
    blk_write(sb->s_bdev, ios, count);
    for (unsigned int i = 0; i < count; ++i)
        errors[targets[i]] = ios[i].error;
}

static void ext2_mapping_get(struct mapping *m)
{
    ihold(container_of(m, struct inode, i_mapping));
}

static void ext2_mapping_put(struct mapping *m)
{
    iput(container_of(m, struct inode, i_mapping));
}

const struct mapping_ops ext2_file_mapping_operations = {
    .get = ext2_mapping_get,
    .put = ext2_mapping_put,
    .read_pages = ext2_read_pages,
    .write_pages = ext2_write_pages,
};

static ssize_t ext2_file_read(struct kiocb *iocb, struct kiov *iov)
{
    struct inode *inode = iocb->file->f_path.dentry->d_inode;
    struct cache_page *pages[MAPPING_READ_MAX];
    loff_t pos = iocb->pos;
    size_t done = 0;
    int ret = 0;

    if (pos < 0)
        return -EINVAL;
    while (iov->count) {
        size_t off = pos % PAGE_SIZE;
        size_t len =
            MIN(iov->count, (size_t)MAPPING_READ_MAX * PAGE_SIZE - off);
        size_t copied = 0;
        unsigned int nr;

        mutex_lock(&inode->mutex);
        if (pos >= inode->i_size) {
            mutex_unlock(&inode->mutex);
            break;
        }
        len = MIN(len, (size_t)(inode->i_size - pos));
        nr = DIV_ROUND_UP(off + len, PAGE_SIZE);
        mapping_get(&inode->i_mapping, (uint64_t)pos / PAGE_SIZE, nr, pages);
        mutex_unlock(&inode->mutex);

        for (unsigned int i = 0; i < nr; ++i) {
            struct cache_page *cp = pages[i];

            if (IS_ERR(cp)) {
                if (!ret)
                    ret = PTR_ERR(cp);
                continue;
            }
            if (!ret) {
                size_t want = MIN((size_t)PAGE_SIZE - off, len - copied);
                size_t count = copy_to_kiov(
                    (const char *)mapping_data(cp) + off, want, iov);

                copied += count;
                done += count;
                pos += count;
                iocb->pos = pos;
                off = 0;
                if (count != want)
                    ret = -EFAULT;
            }
            mapping_put(cp);
        }
        if (ret)
            break;
    }
    return done ? (ssize_t)done : ret;
}

static struct cache_page *ext2_get_tail(struct inode *inode, loff_t pos,
                                        uint32_t *blk)
{
    struct cache_page *cp __free(cache_page) = NULL;
    uint64_t idx = (uint64_t)inode->i_size / PAGE_SIZE;
    int ret;

    assert_mutex_locked(&inode->mutex);
    *blk = 0;
    if (pos <= inode->i_size || !(inode->i_size % PAGE_SIZE) ||
        idx == (uint64_t)pos / PAGE_SIZE)
        return NULL;

    mapping_get(&inode->i_mapping, idx, 1, &cp);
    if (IS_ERR(cp))
        return move(cp);
    ret = ext2_bmap(inode, idx, blk);
    if (ret)
        return ERR_PTR(ret);
    return move(cp);
}

static ssize_t ext2_file_write_page(struct inode *inode, loff_t pos,
                                    struct kiov *iov, size_t len)
{
    struct ext2_sb_info *sbi = ext2_sb_info(inode->i_sb);
    struct cache_page *cp __free(cache_page) = NULL;
    struct cache_page *ip __free(cache_page) = NULL;
    struct cache_page *tail __free(cache_page) = NULL;
    uint64_t idx = (uint64_t)pos / PAGE_SIZE;
    size_t off = pos % PAGE_SIZE;
    size_t copied = 0;
    uint64_t old;
    uint32_t ioff;
    uint32_t blk;
    uint32_t tblk;
    int ret = 0;

    mutex_lock(&inode->mutex);
    ip = ext2_get_inode_page(inode, &ioff);
    if (IS_ERR(ip)) {
        ret = PTR_ERR(move(ip));
        goto out;
    }
    mapping_get(&inode->i_mapping, idx, 1, &cp);
    if (IS_ERR(cp)) {
        ret = PTR_ERR(move(cp));
        goto out;
    }
    tail = ext2_get_tail(inode, pos, &tblk);
    if (IS_ERR(tail)) {
        ret = PTR_ERR(move(tail));
        goto out;
    }
    old = inode->i_blocks;
    ret = ext2_bmap_create(inode, idx, &blk);
    if (ret)
        goto out;

    mutex_lock(&cp->mutex);
    copied = copy_from_kiov_nofault((char *)mapping_data(cp) + off, len, iov);
    if (copied)
        mapping_dirty(cp);
    mutex_unlock(&cp->mutex);

    if (copied) {
        uint64_t end = (uint64_t)pos + copied;
        bool dirty = inode->i_blocks != old || end > (uint64_t)inode->i_size;

        if (tblk) {
            mutex_lock(&tail->mutex);
            mapping_dirty(tail);
            mutex_unlock(&tail->mutex);
        }
        if (end > (uint64_t)inode->i_size)
            inode->i_size = end;
        if (dirty)
            ext2_write_inode(inode, ip, ioff);
    } else if (inode->i_blocks != old) {
        ret = ext2_truncate_blocks(
            inode, DIV_ROUND_UP((uint64_t)inode->i_size, sbi->block_size));
        if (inode->i_blocks != old)
            ext2_write_inode(inode, ip, ioff);
    }
out:
    mutex_unlock(&inode->mutex);
    return ret ? ret : (ssize_t)copied;
}

static ssize_t ext2_file_write(struct kiocb *iocb, struct kiov *iov)
{
    struct inode *inode = iocb->file->f_path.dentry->d_inode;
    struct ext2_inode_info *info = ext2_i(inode);
    loff_t pos = iocb->pos;
    size_t done = 0;
    int ret = 0;

    if (!iov->count)
        return 0;
    mutex_lock(&info->wlock);
    if (iocb->flags & IOCB_APPEND) {
        mutex_lock(&inode->mutex);
        pos = inode->i_size;
        mutex_unlock(&inode->mutex);
    }
    if (pos < 0) {
        ret = -EINVAL;
        goto out;
    }
    if ((uint64_t)pos > UINT32_MAX || iov->count > UINT32_MAX - (uint64_t)pos) {
        ret = -EFBIG;
        goto out;
    }
    while (iov->count) {
        size_t nr =
            MIN((size_t)PAGE_SIZE - (size_t)(pos % PAGE_SIZE), iov->count);
        ssize_t copied = ext2_file_write_page(inode, pos, iov, nr);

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
    mutex_unlock(&info->wlock);
    return done ? (ssize_t)done : ret;
}

loff_t ext2_llseek(struct file *file, loff_t off, int whence)
{
    struct inode *inode = file->f_path.dentry->d_inode;
    loff_t pos = 0;
    int ret = 0;

    mutex_lock(&file->f_pos_lock);
    mutex_lock(&inode->mutex);
    switch (whence) {
    case SEEK_SET:
        pos = off;
        break;
    case SEEK_CUR:
        if (check_add_overflow(file->f_pos, off, &pos))
            ret = -EOVERFLOW;
        break;
    case SEEK_END:
        if (check_add_overflow(inode->i_size, off, &pos))
            ret = -EOVERFLOW;
        break;
    default:
        ret = -EINVAL;
        break;
    }
    if (!ret && pos < 0)
        ret = -EINVAL;
    if (!ret)
        file->f_pos = pos;
    mutex_unlock(&inode->mutex);
    mutex_unlock(&file->f_pos_lock);

    return ret ? ret : pos;
}

static int ext2_file_fsync(struct file *file)
{
    struct inode *inode = file->f_path.dentry->d_inode;
    struct blkdev *bdev = inode->i_sb->s_bdev;
    int ret;

    mutex_lock(&inode->mutex);
    ret = mapping_flush(&inode->i_mapping);
    if (ret)
        goto out;
    ret = mapping_flush(&bdev->mapping);
    if (ret)
        goto out;
    ret = blk_flush(bdev);
out:
    mutex_unlock(&inode->mutex);
    return ret;
}

const struct file_operations ext2_file_operations = {
    .llseek = ext2_llseek,
    .read = ext2_file_read,
    .write = ext2_file_write,
    .fsync = ext2_file_fsync,
};
