#include <nuvix/errno.h>
#include <nuvix/fs.h>
#include <nuvix/layout.h>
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
    mutex_lock(&inode->mutex);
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
    mutex_unlock(&inode->mutex);
    return 0;
}

loff_t generic_llseek(struct file *file, loff_t off, int whence)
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

int noop_fsync(struct file *file)
{
    (void)file;
    return 0;
}
