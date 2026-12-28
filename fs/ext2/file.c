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
        size_t len = MIN_T(uint64_t, (uint64_t)inode->i_size - off, PAGE_SIZE);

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

static void ext2_get(struct mapping *m)
{
    ihold(container_of(m, struct inode, i_mapping));
}

static void ext2_put(struct mapping *m)
{
    iput(container_of(m, struct inode, i_mapping));
}

static int ext2_mkwrite(struct mapping *m, uint64_t index)
{
    struct inode *inode = container_of(m, struct inode, i_mapping);
    struct cache_page *ip __free(cache_page) = NULL;
    uint64_t old = inode->i_blocks;
    uint32_t ioff;
    uint32_t blk;
    bool dirty;
    int ret;

    ip = ext2_get_inode_page(inode, &ioff);
    if (IS_ERR(ip))
        return PTR_ERR(move(ip));
    ret = ext2_bmap_create(inode, (uint32_t)index, &blk);
    if (ret)
        return ret;
    dirty = inode_update(inode, ATTR_MTIME | ATTR_CTIME);
    if (dirty || inode->i_blocks != old)
        ext2_write_inode(inode, ip, ioff);
    return 0;
}

static struct cache_page *ext2_get_tail(struct inode *inode, loff_t pos,
                                        uint32_t *blk)
{
    struct cache_page *cp __free(cache_page) = NULL;
    uint64_t idx = (uint64_t)inode->i_size / PAGE_SIZE;
    int ret;

    assert_mutex_locked(&inode->i_mutex);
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

static ssize_t ext2_commit(struct mapping *m, loff_t pos, struct kiov *iov,
                               size_t len)
{
    struct inode *inode = container_of(m, struct inode, i_mapping);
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

    mutex_lock(&inode->i_mutex);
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
        dirty |= inode_update(inode, ATTR_MTIME | ATTR_CTIME);
        if (dirty)
            ext2_write_inode(inode, ip, ioff);
    } else if (inode->i_blocks != old) {
        ret = ext2_truncate_blocks(
            inode, DIV_ROUND_UP((uint64_t)inode->i_size, sbi->block_size));
        if (inode->i_blocks != old)
            ext2_write_inode(inode, ip, ioff);
    }
out:
    mutex_unlock(&inode->i_mutex);
    return ret ? ret : (ssize_t)copied;
}

const struct mapping_operations ext2_file_mapping_operations = {
    .get = ext2_get,
    .put = ext2_put,
    .read = ext2_read_pages,
    .write = ext2_write_pages,
    .mkwrite = ext2_mkwrite,
    .commit = ext2_commit,
};

static int ext2_file_fsync(struct file *file)
{
    struct inode *inode = file->f_path.dentry->d_inode;
    struct blkdev *bdev = inode->i_sb->s_bdev;
    int ret;

    mutex_lock(&inode->i_mutex);
    ret = mapping_flush(&inode->i_mapping);
    if (ret)
        goto out;
    ret = mapping_flush(&bdev->mapping);
    if (ret)
        goto out;
    ret = blk_flush(bdev);
out:
    mutex_unlock(&inode->i_mutex);
    return ret;
}

const struct file_operations ext2_file_operations = {
    .llseek = generic_llseek,
    .read = generic_file_read,
    .write = generic_file_write,
    .fsync = ext2_file_fsync,
};
