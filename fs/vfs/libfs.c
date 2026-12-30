#include <nuvix/errno.h>
#include <nuvix/fs.h>
#include <nuvix/kiov.h>
#include <nuvix/layout.h>
#include <nuvix/mapping.h>
#include <nuvix/math.h>

int simple_statfs(struct super_block *sb, struct statfs *buf)
{
    buf->f_type = sb->s_magic;
    buf->f_bsize = PAGE_SIZE;
    buf->f_namelen = VFS_NAME_MAX;
    buf->f_frsize = PAGE_SIZE;
    return 0;
}

int simple_getattr(struct inode *inode, struct kstat *stat)
{
    mutex_lock(&inode->i_mutex);
    stat->ino = inode->i_ino;
    stat->rdev = inode->i_rdev;
    stat->mode = inode->i_mode;
    stat->nlink = inode->i_nlink;
    stat->size = inode->i_size;
    stat->blocks = inode->i_blocks;
    stat->blksize = PAGE_SIZE;
    stat->atime = inode->i_atime;
    stat->mtime = inode->i_mtime;
    stat->ctime = inode->i_ctime;
    mutex_unlock(&inode->i_mutex);
    return 0;
}

loff_t generic_llseek(struct file *file, loff_t off, int whence)
{
    struct inode *inode = file->f_path.dentry->d_inode;
    loff_t pos = 0;
    int ret = 0;

    mutex_lock(&file->f_pos_lock);
    mutex_lock(&inode->i_mutex);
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
    mutex_unlock(&inode->i_mutex);
    mutex_unlock(&file->f_pos_lock);

    return ret ? ret : pos;
}

ssize_t generic_file_read(struct kiocb *iocb, struct kiov *iov)
{
    struct inode *inode = iocb->file->f_path.dentry->d_inode;
    struct cache_page *pages[MAPPING_READ_MAX];
    loff_t pos = iocb->pos;
    size_t done = 0;
    int ret = 0;

    while (iov->count) {
        size_t off = (size_t)(pos % PAGE_SIZE);
        size_t len =
            MIN(iov->count, (size_t)MAPPING_READ_MAX * PAGE_SIZE - off);
        size_t copied = 0;
        uint64_t idx;
        unsigned int nr;
        unsigned int ahead;
        bool issued;

        mutex_lock(&inode->i_mutex);
        if (pos >= inode->i_size) {
            mutex_unlock(&inode->i_mutex);
            break;
        }
        len = MIN_T(size_t, len, inode->i_size - pos);
        idx = (uint64_t)pos / PAGE_SIZE;
        nr = DIV_ROUND_UP(off + len, PAGE_SIZE);
        ahead = file_readahead(iocb->file, idx, nr, inode->i_size);
        issued = mapping_get_ahead(&inode->i_mapping, idx, nr, ahead, pages);
        file_readahead_update(iocb->file, idx, nr, ahead, issued);
        mutex_unlock(&inode->i_mutex);

        for (unsigned int i = 0; i < nr; ++i) {
            struct cache_page *cp = pages[i];

            if (IS_ERR(cp)) {
                if (!ret)
                    ret = PTR_ERR(cp);
                continue;
            }
            if (!ret) {
                size_t want = MIN(PAGE_SIZE - off, len - copied);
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

ssize_t generic_file_write(struct kiocb *iocb, struct kiov *iov)
{
    struct inode *inode = iocb->file->f_path.dentry->d_inode;
    struct mapping *m = &inode->i_mapping;
    loff_t maxbytes = inode->i_sb->s_maxbytes;
    loff_t pos = iocb->pos;
    size_t done = 0;
    int ret = 0;

    mutex_lock(&inode->i_wlock);
    if (iocb->flags & IOCB_APPEND) {
        mutex_lock(&inode->i_mutex);
        pos = inode->i_size;
        mutex_unlock(&inode->i_mutex);
    }
    if (maxbytes &&
        (pos > maxbytes || iov->count > (uint64_t)(maxbytes - pos))) {
        ret = -EFBIG;
        goto out;
    }
    while (iov->count) {
        size_t nr = MIN_T(size_t, PAGE_SIZE - (pos % PAGE_SIZE), iov->count);
        ssize_t copied = m->m_ops->commit(m, pos, iov, nr);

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
        if (!(iocb->flags & IOCB_WRITEBACK))
            mapping_balance(m);
    }
out:
    mutex_unlock(&inode->i_wlock);
    return done ? (ssize_t)done : ret;
}

int noop_fsync(struct file *file)
{
    (void)file;
    return 0;
}
