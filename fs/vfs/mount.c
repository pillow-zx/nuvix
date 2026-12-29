#include <nuvix/blkdev.h>
#include <nuvix/cmdline.h>
#include <nuvix/string.h>
#include <nuvix/errno.h>
#include <nuvix/mapping.h>
#include <nuvix/printk.h>
#include <nuvix/alloc.h>
#include <nuvix/syscall.h>
#include <nuvix/uaccess.h>
#include <nuvix/vfs.h>
#include <asm/trap.h>

LIST_HEAD(mounts);
static DEFINE_SPINLOCK(mntlock);
static struct mount *rootmnt;
DEFINE_MUTEX(mount_mutex);

static struct mount *find_mount(const struct path *path)
{
    struct mount *mnt;

    assert_spin_locked(&mntlock);
    for_each_mount (mnt)
        if (mnt->parent == path->mnt && mnt->mntpoint == path->dentry)
            return mnt;
    return NULL;
}

bool is_mntpoint(const struct path *path)
{
    bool found;

    assert_mutex_locked(&mount_mutex);
    spin_lock(&mntlock);
    found = find_mount(path) != NULL;
    spin_unlock(&mntlock);
    return found;
}

void mnt_put(struct mount *mnt)
{
    spin_lock(&mntlock);
    refcount_dec(&mnt->refs);
    spin_unlock(&mntlock);
}

void vfs_follow_mount(struct path *path)
{
    for (;;) {
        struct mount *mnt;
        struct path next;

        spin_lock(&mntlock);
        mnt = find_mount(path);
        if (!mnt) {
            spin_unlock(&mntlock);
            return;
        }
        next = (struct path){.mnt = mnt, .dentry = mnt->sb->s_root};
        path_get(&next);
        spin_unlock(&mntlock);
        path_put(path);
        *path = next;
    }
}

static unsigned int mount_flags(unsigned long flags, unsigned int old)
{
    if (flags & MS_STRICTATIME)
        flags &= ~(MS_RELATIME | MS_NOATIME);
    else if (flags & MS_NOATIME)
        flags &= ~MS_RELATIME;
    else if (!(flags & MS_REMOUNT))
        flags |= MS_RELATIME;
    else if (!(flags & MS_ATIME_MASK))
        flags |= old & MS_ATIME_MASK;
    return flags & MS_MOUNT_MASK;
}

static int mount_create(struct blkdev *dev, const struct file_system_type *type,
                        const struct path *target, unsigned long options)
{
    unsigned int flags = mount_flags(options, 0);
    struct mount *mnt __free(kfree) = NULL;
    struct mount *entry;

    assert_mutex_locked(&mount_mutex);
    if (dev) {
        for_each_mount (entry)
            if (entry->sb->s_bdev == dev)
                return -EBUSY;
    }

    mnt = kmalloc(sizeof(*mnt), ALLOC_WAIT | ALLOC_ZERO);
    if (!mnt)
        return -ENOMEM;
    mnt->sb = vfs_open_super(dev, type, flags);
    if (IS_ERR(mnt->sb))
        return PTR_ERR(mnt->sb);
    if (sb_readonly(mnt->sb))
        flags |= MS_RDONLY;
    mnt->flags = flags;
    refcount_set(&mnt->refs, 1);
    if (target) {
        path_get(target);
        mnt->parent = target->mnt;
        mnt->mntpoint = target->dentry;
    }

    spin_lock(&mntlock);
    list_add_tail(&mnt->node, &mounts);
    if (!target)
        rootmnt = mnt;
    spin_unlock(&mntlock);
    keep(mnt);
    return 0;
}

static int remount(const struct path *dst, unsigned long flags)
{
    struct mount *mnt = dst->mnt;
    unsigned int next = mount_flags(flags, mnt->flags);
    struct super_block *sb = mnt->sb;

    assert_mutex_locked(&mount_mutex);
    if (dst->dentry != sb->s_root)
        return -EINVAL;
    if (!(next & MS_RDONLY) && sb_readonly(sb))
        return -EROFS;
    if ((next & MS_RDONLY) && !mnt_readonly(mnt))
        return -EOPNOTSUPP;

    store_relaxed(&mnt->flags, next);
    return 0;
}

static int mount(struct blkdev *dev, const struct file_system_type *fstype,
                 const char *target, unsigned long flags)
{
    struct path dst = {0};
    struct inode *inode;
    int ret;

    mutex_lock(&mount_mutex);
    ret = vfs_look(target, &dst);
    if (ret)
        goto out;
    if (flags & MS_REMOUNT) {
        ret = remount(&dst, flags);
        goto out;
    }
    vfs_follow_mount(&dst);
    inode = dst.dentry->d_inode;
    if (!S_ISDIR(inode->i_mode)) {
        ret = -ENOTDIR;
        goto out;
    }
    mutex_lock(&inode->i_mutex);
    ret = inode->i_nlink ? 0 : -ENOENT;
    mutex_unlock(&inode->i_mutex);
    if (ret)
        goto out;
    ret = mount_create(dev, fstype, &dst, flags);
out:
    mutex_unlock(&mount_mutex);
    path_put(&dst);
    return ret;
}

static struct blkdev *root_device(void)
{
    struct blkdev *dev;
    static const char prefix[] = "/dev/";
    const size_t len = sizeof(prefix) - 1;
    char root[sizeof(prefix) - 1 + sizeof(dev->name)];
    int ret = cmdline_get("root", root, sizeof(root));

    if (ret)
        return ERR_PTR(ret);
    if (strlen(root) <= len || memcmp(root, prefix, len))
        return ERR_PTR(-EINVAL);
    for_each_blkdev (dev)
        if (!strcmp(dev->name, root + len))
            return dev;
    return ERR_PTR(-ENODEV);
}

int vfs_mount(void)
{
    struct blkdev *dev = root_device();
    unsigned int flags = cmdline_has("ro") ? MS_RDONLY : 0;
    int ret;

    if (IS_ERR(dev))
        return PTR_ERR(dev);
    mutex_lock(&mount_mutex);
    ret = mount_create(dev, NULL, NULL, flags);
    mutex_unlock(&mount_mutex);
#ifdef CONFIG_DEVTMPFS
    if (!ret)
        ret = mount(NULL, vfs_find_type("devtmpfs"), "/dev", 0);
#endif
    return ret;
}

int vfs_get_root(struct path *path)
{
    spin_lock(&mntlock);
    if (!rootmnt) {
        spin_unlock(&mntlock);
        return -ENODEV;
    }
    *path = (struct path){.mnt = rootmnt, .dentry = rootmnt->sb->s_root};
    path_get(path);
    spin_unlock(&mntlock);
    vfs_follow_mount(path);
    return 0;
}

static struct blkdev *mount_device(const char *source)
{
    struct path src = {0};
    struct blkdev *dev;
    struct inode *inode;
    int ret;

    if (!source)
        return ERR_PTR(-EINVAL);
    ret = vfs_look(source, &src);
    if (ret)
        return ERR_PTR(ret);
    inode = src.dentry->d_inode;
    if (mnt_flags(src.mnt) & MS_NODEV)
        dev = ERR_PTR(-EACCES);
    else if (!S_ISBLK(inode->i_mode))
        dev = ERR_PTR(-ENOTBLK);
    else
        dev = blkdev_find(inode->i_rdev);
    path_put(&src);
    return dev ? dev : ERR_PTR(-ENXIO);
}

DEFINE_SYSCALL(mount, const char *, usource, const char *, utarget,
               const char *, utype, unsigned long, flags, const char *, udata)
{
    char *source __free(kfree) = NULL;
    char *target __free(kfree) = NULL;
    char *type __free(kfree) = NULL;
    const struct file_system_type *fstype;
    struct blkdev *dev = NULL;

    if ((flags & MS_MGC_MSK) == MS_MGC_VAL)
        flags &= ~MS_MGC_MSK;
    if (flags & ~(MS_MOUNT_MASK | MS_STRICTATIME | MS_REMOUNT | MS_SILENT))
        return -EINVAL;
    if (udata) {
        char option;

        if (copy_from_user(&option, udata, sizeof(option)))
            return -EFAULT;
        if (option)
            return -EINVAL;
    }
    target = get_pathname(utarget);
    if (IS_ERR(target))
        return PTR_ERR(move(target));
    if (flags & MS_REMOUNT)
        return mount(NULL, NULL, target, flags);

    if (usource) {
        source = get_pathname(usource);
        if (IS_ERR(source))
            return PTR_ERR(move(source));
    }
    type = get_pathname(utype);
    if (IS_ERR(type))
        return PTR_ERR(move(type));
    fstype = vfs_find_type(type);
    if (!fstype)
        return -ENODEV;

    if (!fstype->nodev) {
        dev = mount_device(source);
        if (IS_ERR(dev))
            return PTR_ERR(dev);
    }
    return mount(dev, fstype, target, flags);
}

DEFINE_SYSCALL(umount2, const char *, utarget, int, flags)
{
    char *target __free(kfree) = NULL;
    struct path dst = {0};
    struct mount *mnt;
    int ret;

    if (flags)
        return -EINVAL;
    target = get_pathname(utarget);
    if (IS_ERR(target))
        return PTR_ERR(move(target));

    mutex_lock(&mount_mutex);
    ret = vfs_look(target, &dst);
    if (ret)
        goto out;
    mnt = dst.mnt;
    if (dst.dentry != mnt->sb->s_root) {
        ret = -EINVAL;
        goto out;
    }
    spin_lock(&mntlock);
    if (!mnt->parent || refcount_read(&mnt->refs) != 2) {
        spin_unlock(&mntlock);
        ret = -EBUSY;
        goto out;
    }
    list_del(&mnt->node);
    spin_unlock(&mntlock);

    path_put(&dst);
    vfs_close_super(mnt->sb, mnt->flags);
    dput(mnt->mntpoint);
    mnt_put(mnt->parent);
    kfree(mnt);
    ret = 0;
out:
    mutex_unlock(&mount_mutex);
    path_put(&dst);
    return ret;
}

DEFINE_SYSCALL(sync)
{
    struct mount *mnt;

    mutex_lock(&mount_mutex);
    mapping_wblock();
    mapping_sync();
    for_each_mount (mnt) {
        if (!mnt_readonly(mnt) && mnt->sb->s_bdev) {
            int ret = blk_flush(mnt->sb->s_bdev);

            if (ret)
                pr_warn("block device flush failed (%d)\n", ret);
        }
    }
    mapping_wbunlock();
    mutex_unlock(&mount_mutex);
    return 0;
}
