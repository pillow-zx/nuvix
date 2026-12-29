#include <nuvix/vfs.h>
#include <nuvix/errno.h>

static struct timespec64 inode_normalize_time(const struct inode *inode,
                                              struct timespec64 ts)
{
    const struct super_block *sb = inode->i_sb;

    if (ts.tv_sec < sb->s_time_min)
        return (struct timespec64){.tv_sec = sb->s_time_min};
    if (ts.tv_sec > sb->s_time_max)
        return (struct timespec64){.tv_sec = sb->s_time_max};
    if (sb->s_time_gran == NSEC_PER_SEC)
        ts.tv_nsec = 0;
    return ts;
}

static struct timespec64 inode_timespec(const struct inode *inode)
{
    struct timespec64 now;

    if (time_get_realtime(&now))
        time_get_monotonic(&now);
    return inode_normalize_time(inode, now);
}

static bool update_time(struct timespec64 *field, struct timespec64 now)
{
    if (field->tv_sec == now.tv_sec && field->tv_nsec == now.tv_nsec)
        return false;
    *field = now;
    return true;
}

bool inode_update(struct inode *inode, unsigned int flags)
{
    struct timespec64 now = inode_timespec(inode);
    bool changed = false;

    if (flags & ATTR_ATIME)
        changed |= update_time(&inode->i_atime, now);
    if (flags & ATTR_MTIME)
        changed |= update_time(&inode->i_mtime, now);
    if (flags & ATTR_CTIME)
        changed |= update_time(&inode->i_ctime, now);
    return changed;
}

void inode_apply_attr(struct inode *inode, const struct iattr *attr)
{
    unsigned int valid = attr->ia_valid;

    if (valid & ATTR_MODE)
        inode->i_mode = (inode->i_mode & S_IFMT) | (attr->ia_mode & 07777);
    if (valid & ATTR_ATIME)
        inode->i_atime = attr->ia_atime;
    if (valid & ATTR_MTIME)
        inode->i_mtime = attr->ia_mtime;
    if (valid & ATTR_CTIME)
        inode->i_ctime = attr->ia_ctime;
}

static bool time_before_eq(struct timespec64 a, struct timespec64 b)
{
    return a.tv_sec < b.tv_sec ||
           (a.tv_sec == b.tv_sec && a.tv_nsec <= b.tv_nsec);
}

static bool atime_needs_update(const struct inode *inode, struct timespec64 now)
{
    struct timespec64 atime = inode->i_atime;

    if (atime.tv_sec == now.tv_sec && atime.tv_nsec == now.tv_nsec)
        return false;
    return time_before_eq(atime, inode->i_mtime) ||
           time_before_eq(atime, inode->i_ctime) ||
           (now.tv_sec > atime.tv_sec &&
            (uint64_t)now.tv_sec - (uint64_t)atime.tv_sec >= 24 * 60 * 60);
}

void vfs_update(const struct path *path)
{
    struct inode *inode = path->dentry->d_inode;
    struct iattr attr = {.ia_valid = ATTR_ATIME};
    unsigned int flags = mnt_flags(path->mnt);

    if ((flags & (MS_RDONLY | MS_NOATIME)) ||
        ((flags & MS_NODIRATIME) && S_ISDIR(inode->i_mode)) ||
        !inode->i_ops->setattr)
        return;

    mutex_lock(&inode->i_mutex);
    attr.ia_atime = inode_timespec(inode);
    if (!(flags & MS_RELATIME) || atime_needs_update(inode, attr.ia_atime))
        inode->i_ops->setattr(inode, &attr);
    mutex_unlock(&inode->i_mutex);
}

int vfs_setattr(const struct path *path, struct iattr *attr)
{
    struct inode *inode = path->dentry->d_inode;
    unsigned int valid = attr->ia_valid;
    bool resize = valid & ATTR_SIZE;
    struct timespec64 now;
    int ret;

    if (mnt_readonly(path->mnt))
        return -EROFS;
    if (!inode->i_ops->setattr)
        return -EOPNOTSUPP;

    if (resize)
        mutex_lock(&inode->i_wlock);
    mutex_lock(&inode->i_mutex);

    now = inode_timespec(inode);
    if (valid & ATTR_ATIME)
        attr->ia_atime = valid & ATTR_ATIME_SET
                             ? inode_normalize_time(inode, attr->ia_atime)
                             : now;
    if (valid & ATTR_MTIME)
        attr->ia_mtime = valid & ATTR_MTIME_SET
                             ? inode_normalize_time(inode, attr->ia_mtime)
                             : now;
    if (valid & ATTR_CTIME)
        attr->ia_ctime = now;
    ret = inode->i_ops->setattr(inode, attr);

    mutex_unlock(&inode->i_mutex);
    if (resize)
        mutex_unlock(&inode->i_wlock);
    return ret;
}
