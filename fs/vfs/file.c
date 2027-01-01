#include <nuvix/blkdev.h>
#include <nuvix/kiov.h>
#include <nuvix/path.h>
#include <nuvix/vfs.h>
#include <nuvix/errno.h>
#include <nuvix/refcount.h>
#include <nuvix/alloc.h>
#include <nuvix/mutex.h>
#include <nuvix/macro.h>
#include <nuvix/math.h>
#include <nuvix/string.h>
#include <nuvix/syscall.h>
#include <nuvix/spinlock.h>
#include <nuvix/fdtable.h>
#include <nuvix/bitmap.h>
#include <nuvix/wait.h>
#include <nuvix/uaccess.h>
#include <asm/trap.h>

#define VFS_OPEN_FLAGS                                                         \
    (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_NONBLOCK |          \
     O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_PATH | O_NOCTTY)

static const struct file_operations opath_file_operations = {0};

static struct file *file_open_path(struct path resolved, unsigned int flags,
                                   const struct file_operations *fops)
{
    struct file *file __free(kfree) =
        kmalloc(sizeof(*file), ALLOC_WAIT | ALLOC_ZERO);
    int ret;

    if (!file) {
        path_put(&resolved);
        return ERR_PTR(-ENOMEM);
    }

    refcount_set(&file->f_count, 1);
    mutex_init(&file->f_pos_lock);
    file->f_flags = flags;
    file->f_pos = 0;
    file->f_inode = resolved.dentry->d_inode;
    file->f_ops = fops;
    file->f_path = move(resolved);

    file->f_mode = file_mode(flags);
    if (file->f_mode & FMODE_PATH)
        return move(file);

    file->f_mode |= FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE;
    if (S_ISREG(file->f_inode->i_mode) || S_ISDIR(file->f_inode->i_mode))
        file->f_mode |= FMODE_ATOMIC;

    if (file->f_ops->open) {
        ret = file->f_ops->open(file);
        if (ret) {
            path_put(&file->f_path);
            return ERR_PTR(ret);
        }
    }

    file->f_flags &= ~O_NOCTTY;
    if (!file->f_ops->llseek) {
        file->f_mode &=
            ~(FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE | FMODE_ATOMIC);
        file->f_mode |= FMODE_STREAM;
    }
    return move(file);
}

static inline umode_t apply_umask(umode_t mode)
{
    return (mode & 07777) & ~READ_ONCE(current->fs->umask);
}

struct file *vfs_open(int dirfd, const char *path, unsigned long flags,
                      umode_t mode)
{
    struct path resolved = {0};
    struct file *file;
    const struct file_operations *fops;
    unsigned int access;
    unsigned int lookup;
    struct inode *inode;
    int ret;

    if (flags & O_PATH) {
        flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        access = 0;
    } else {
        flags &= ~O_LARGEFILE;
        if (flags & ~VFS_OPEN_FLAGS)
            return ERR_PTR(-EOPNOTSUPP);
        access = flags & O_ACCMODE;
        if (access == O_ACCMODE)
            return ERR_PTR(-EINVAL);
        if ((flags & (O_CREAT | O_DIRECTORY)) == (O_CREAT | O_DIRECTORY))
            return ERR_PTR(-EINVAL);
    }

    lookup = flags & O_NOFOLLOW ? 0 : PATH_FOLLOW;
    if (flags & O_CREAT) {
        mode = apply_umask(mode);
        lookup |= PATH_CREATE;
        if (flags & O_EXCL)
            lookup |= PATH_EXCL;
    }

    ret = vfs_lookup(dirfd, path, lookup, mode, &resolved);
    if (ret)
        return ERR_PTR(ret);

    inode = resolved.dentry->d_inode;
    if ((flags & O_DIRECTORY) && !S_ISDIR(inode->i_mode)) {
        ret = -ENOTDIR;
        goto fail;
    }
    if (flags & O_PATH) {
        fops = &opath_file_operations;
    } else {
        if (S_ISLNK(inode->i_mode)) {
            ret = -ELOOP;
            goto fail;
        }
        if (S_ISSOCK(inode->i_mode)) {
            ret = -ENXIO;
            goto fail;
        }
        if ((S_ISCHR(inode->i_mode) || S_ISBLK(inode->i_mode)) &&
            (mnt_flags(resolved.mnt) & MS_NODEV)) {
            ret = -EACCES;
            goto fail;
        }
        if (S_ISBLK(inode->i_mode))
            fops = &blkdev_file_operations;
        else if (S_ISFIFO(inode->i_mode))
            fops = &fifo_file_operations;
        else
            fops = inode->i_fops;
        if (!fops) {
            ret = -EOPNOTSUPP;
            goto fail;
        }
        if (S_ISDIR(inode->i_mode) &&
            (access != O_RDONLY || (flags & (O_CREAT | O_TRUNC)))) {
            ret = (flags & O_CREAT) && (flags & O_EXCL) ? -EEXIST : -EISDIR;
            goto fail;
        }

        if (S_ISREG(inode->i_mode) &&
            (access != O_RDONLY || (flags & O_TRUNC)) &&
            mnt_readonly(resolved.mnt)) {
            ret = -EROFS;
            goto fail;
        }
    }

    file =
        file_open_path(move(resolved),
                       flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC), fops);
    if (IS_ERR(file))
        return file;

    if ((flags & O_TRUNC) && S_ISREG(inode->i_mode)) {
        struct iattr attr = {.ia_valid = ATTR_SIZE | ATTR_MTIME | ATTR_CTIME};

        ret = vfs_setattr(&file->f_path, &attr);
        if (ret) {
            fput(file);
            return ERR_PTR(ret);
        }
    }

    return file;

fail:
    path_put(&resolved);
    return ERR_PTR(ret);
}

struct file *vfs_open_exec(const char *path)
{
    struct path resolved = {0};
    struct inode *inode;
    int ret;

    ret = vfs_look(path, &resolved);
    if (ret)
        return ERR_PTR(ret);

    inode = resolved.dentry->d_inode;
    if (!S_ISREG(inode->i_mode) || (mnt_flags(resolved.mnt) & MS_NOEXEC)) {
        path_put(&resolved);
        return ERR_PTR(-EACCES);
    }
    if (!inode->i_fops) {
        path_put(&resolved);
        return ERR_PTR(-EOPNOTSUPP);
    }
    return file_open_path(move(resolved), O_RDONLY, inode->i_fops);
}

ssize_t vfs_read(struct kiocb *iocb, struct kiov *iov)
{
    ssize_t ret;

    if (!iocb->file->f_ops->read)
        return -EINVAL;
    if (!iov->count)
        return 0;
    ret = iocb->file->f_ops->read(iocb, iov);
    if (ret >= 0 && iocb->file->f_path.dentry &&
        S_ISREG(iocb->file->f_inode->i_mode))
        vfs_update(&iocb->file->f_path);
    return ret;
}

ssize_t vfs_write(struct kiocb *iocb, struct kiov *iov)
{
    if (!iocb->file->f_ops->write)
        return -EINVAL;
    if (!iov->count && !S_ISSOCK(iocb->file->f_inode->i_mode))
        return 0;
    return iocb->file->f_ops->write(iocb, iov);
}

struct file *fget(struct file *file)
{
    if (file)
        refcount_inc(&file->f_count);
    return file;
}

static void flock_release(struct file *file)
{
    struct inode *inode = file->f_inode;
    unsigned long flags;

    spin_lock_irqsave(&inode->i_wait.lock, flags);
    if (file->f_flock_state == 0) {
        spin_unlock_irqrestore(&inode->i_wait.lock, flags);
        return;
    }

    if (file->f_flock_state == LOCK_SH)
        inode->i_flock--;
    else if (file->f_flock_state == LOCK_EX)
        inode->i_flock = 0;
    file->f_flock_state = 0;
    if (inode->i_flock <= 1)
        wake_up_all_locked(&inode->i_wait);
    spin_unlock_irqrestore(&inode->i_wait.lock, flags);
}

int fput(struct file *file)
{
    int ret = 0;

    if (!file)
        return 0;
    if (!refcount_dec_and_test(&file->f_count))
        return 0;

    if (file->f_flock_state)
        flock_release(file);
    if (file->f_ops->release)
        ret = file->f_ops->release(file);

    path_put(&file->f_path);
    kfree(file);
    return ret;
}

unsigned int file_readahead(const struct file *file, uint64_t idx,
                            unsigned int nr, loff_t size)
{
    const struct file_ra *ra = &file->f_ra;
    uint64_t total = ALIGN_UP((uint64_t)size, PAGE_SIZE) >> PAGE_SHIFT;
    uint64_t win_start;
    unsigned int window;
    unsigned int ahead = 0;

    if (mapping_unevictable(&file->f_inode->i_mapping))
        return 0;
    if (idx + nr >= total || nr >= MAPPING_READ_MAX)
        return 0;

    win_start = ra->next > ra->window ? ra->next - ra->window : 0;
    if (idx < win_start || idx > ra->next || idx + nr <= ra->next)
        return 0;

    window = ra->window ? ra->window * 2 : 4U;
    window = MIN_T(unsigned int, window, MAPPING_READ_MAX);
    if (window > nr)
        ahead = window - nr;
    return MIN_T(unsigned int, ahead, total - (idx + nr));
}

void file_readahead_update(struct file *file, uint64_t idx, unsigned int nr,
                           unsigned int ahead, bool issued)
{
    struct file_ra *ra = &file->f_ra;
    uint64_t win_start = ra->next > ra->window ? ra->next - ra->window : 0;

    if (idx >= win_start && idx + nr <= ra->next)
        return;
    if (issued && nr < MAPPING_READ_MAX && idx >= win_start &&
        idx <= ra->next) {
        ra->window = nr + ahead;
        ra->next = idx + nr + ahead;
        return;
    }
    ra->window = 0;
    ra->next = idx + nr;
}

DEFINE_SYSCALL(umask, int, mask)
{
    struct fs_struct *fs = current->fs;
    unsigned int old;

    spin_lock(&fs->lock);
    old = fs->umask;
    WRITE_ONCE(fs->umask, mask & 0777);
    spin_unlock(&fs->lock);
    return old;
}

DEFINE_SYSCALL(openat, int, dirfd, const char *, upath, unsigned long, flags,
               umode_t, mode)
{
    bool cloexec = flags & O_CLOEXEC;
    char *path __free(kfree) = get_pathname(upath);
    struct file *file __free(fput) = NULL;
    int fd;

    if (IS_ERR(path))
        return PTR_ERR(move(path));
    fd = fd_alloc(current->fdtable);
    if (fd < 0)
        return fd;
    file = vfs_open(dirfd, path, flags, mode);
    if (IS_ERR(file)) {
        fd_release(current->fdtable, fd);
        return PTR_ERR(move(file));
    }
    fd_install(current->fdtable, (unsigned long)fd, move(file), cloexec);
    return fd;
}

char *get_pathname(const char *upath)
{
    char *path __free(kfree) = kmalloc(PATH_MAX, ALLOC_WAIT);
    ssize_t len;

    if (!path)
        return ERR_PTR(-ENOMEM);
    len = strncpy_from_user(path, upath, PATH_MAX);
    if (len < 0)
        return ERR_PTR(len);
    if (len == PATH_MAX)
        return ERR_PTR(-ENAMETOOLONG);
    return move(path);
}

static struct dentry *start_create_com(int dirfd, const char *path,
                                       struct path *parent, const char **lastp,
                                       size_t *lenp)
{
    struct path target = {0};
    struct inode *dir;
    const char *last;
    size_t len;
    int ret;

    ret = vfs_lookparent(dirfd, path, parent, &last, &len);
    if (ret)
        return ERR_PTR(ret);
    if (!len || (len == 1 && last[0] == '.') ||
        (len == 2 && last[0] == '.' && last[1] == '.')) {
        ret = -EEXIST;
        goto out;
    }
    dir = parent->dentry->d_inode;
    mutex_lock(&dir->i_mutex);
    ret = vfs_lookone(parent, last, len, &target);
    if (ret)
        goto unlock;
    if (target.dentry->d_inode) {
        ret = -EEXIST;
        goto unlock;
    }
    if (mnt_readonly(parent->mnt)) {
        ret = -EROFS;
        goto unlock;
    }
    mnt_put(target.mnt);
    if (lastp)
        *lastp = last;
    if (lenp)
        *lenp = len;
    return target.dentry;

unlock:
    mutex_unlock(&dir->i_mutex);
    path_put(&target);
out:
    path_put(parent);
    return ERR_PTR(ret);
}

static void end_creating(struct path *parent, struct dentry *dentry)
{
    mutex_unlock(&parent->dentry->d_inode->i_mutex);
    dput(dentry);
    path_put(parent);
}

static struct dentry *start_create(int dirfd, const char *path,
                                   struct path *parent)
{
    const char *last;
    size_t len;
    struct dentry *dentry = start_create_com(dirfd, path, parent, &last, &len);

    if (IS_ERR(dentry))
        return dentry;
    if (last[len] == '/') {
        end_creating(parent, dentry);
        return ERR_PTR(-ENOENT);
    }
    return dentry;
}

static struct dentry *start_create_dir(int dirfd, const char *path,
                                       struct path *parent)
{
    return start_create_com(dirfd, path, parent, NULL, NULL);
}

int vfs_mknod(int dirfd, const char *path, umode_t mode, dev_t dev,
              struct path *out)
{
    struct path parent = {0};
    struct dentry *dentry;
    struct inode *dir;
    int ret;

    mode = (mode & S_IFMT) | apply_umask(mode);
    dentry = start_create(dirfd, path, &parent);
    if (IS_ERR(dentry))
        return PTR_ERR(dentry);
    dir = parent.dentry->d_inode;
    ret =
        dir->i_ops->mknod ? dir->i_ops->mknod(dir, dentry, mode, dev) : -EPERM;
    if (!ret && out) {
        out->mnt = parent.mnt;
        out->dentry = dentry;
        path_get(out);
    }
    end_creating(&parent, dentry);
    return ret;
}

DEFINE_SYSCALL(mknodat, int, dirfd, const char *, upath, umode_t, mode, dev_t,
               dev)
{
    char *path __free(kfree) = NULL;

    switch (mode & S_IFMT) {
    case S_IFCHR:
    case S_IFBLK:
        break;
    case S_IFIFO:
    case S_IFSOCK:
        dev = 0;
        break;
    case 0:
    case S_IFREG:
        return -EOPNOTSUPP;
    default:
        return -EINVAL;
    }
    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));
    return vfs_mknod(dirfd, path, mode, dev, NULL);
}

DEFINE_SYSCALL(mkdirat, int, dirfd, const char *, upath, umode_t, mode)
{
    char *path __free(kfree) = get_pathname(upath);
    struct path parent = {0};
    struct dentry *dentry;
    struct dentry *created;
    struct inode *dir;
    int ret;

    if (IS_ERR(path))
        return PTR_ERR(move(path));
    dentry = start_create_dir(dirfd, path, &parent);
    if (IS_ERR(dentry))
        return PTR_ERR(dentry);
    dir = parent.dentry->d_inode;
    if (!dir->i_ops->mkdir) {
        ret = -EPERM;
    } else {
        created = dir->i_ops->mkdir(dir, dentry, apply_umask(mode));
        ret = IS_ERR(created) ? PTR_ERR(created) : 0;
    }
    end_creating(&parent, dentry);
    return ret;
}

DEFINE_SYSCALL(unlinkat, int, dirfd, const char *, upath, unsigned int, flags)
{
    bool directory = flags & AT_REMOVEDIR;
    char *path __free(kfree) = NULL;
    struct path parent = {0};
    struct path target = {0};
    struct inode *dir;
    struct inode *inode;
    const char *last;
    size_t len;
    int ret;

    if (flags & ~AT_REMOVEDIR)
        return -EINVAL;
    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));
    ret = vfs_lookparent(dirfd, path, &parent, &last, &len);
    if (ret)
        return ret;
    if (!len) {
        ret = directory ? -EBUSY : -EISDIR;
        goto out;
    }
    if ((len == 1 && last[0] == '.') ||
        (len == 2 && last[0] == '.' && last[1] == '.')) {
        ret = directory ? (len == 1 ? -EINVAL : -ENOTEMPTY) : -EISDIR;
        goto out;
    }
    dir = parent.dentry->d_inode;
    mutex_lock(&mount_mutex);
    mutex_lock(&dir->i_mutex);
    ret = vfs_lookone(&parent, last, len, &target);
    if (ret)
        goto unlock;
    inode = target.dentry->d_inode;
    if (!inode) {
        ret = -ENOENT;
        goto unlock;
    }
    if (directory && !S_ISDIR(inode->i_mode)) {
        ret = -ENOTDIR;
        goto unlock;
    }
    if (!directory && (S_ISDIR(inode->i_mode) || last[len] == '/')) {
        ret = S_ISDIR(inode->i_mode) ? -EISDIR : -ENOTDIR;
        goto unlock;
    }
    if (is_mntpoint(&target)) {
        ret = -EBUSY;
        goto unlock;
    }
    if (mnt_readonly(parent.mnt)) {
        ret = -EROFS;
        goto unlock;
    }
    mutex_lock(&inode->i_mutex);
    if (directory)
        ret =
            dir->i_ops->rmdir ? dir->i_ops->rmdir(dir, target.dentry) : -EPERM;
    else
        ret = dir->i_ops->unlink ? dir->i_ops->unlink(dir, target.dentry)
                                 : -EPERM;
    if (!ret)
        dcache_drop(target.dentry);
    mutex_unlock(&inode->i_mutex);
unlock:
    mutex_unlock(&dir->i_mutex);
    mutex_unlock(&mount_mutex);
out:
    path_put(&target);
    path_put(&parent);
    return ret;
}

DEFINE_SYSCALL(symlinkat, const char *, utarget, int, dirfd, const char *,
               upath)
{
    char *target __free(kfree) = get_pathname(utarget);
    char *path __free(kfree) = NULL;
    struct path parent = {0};
    struct dentry *dentry;
    struct inode *dir;
    int ret;

    if (IS_ERR(target))
        return PTR_ERR(move(target));
    if (!*target)
        return -ENOENT;
    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));
    dentry = start_create(dirfd, path, &parent);
    if (IS_ERR(dentry))
        return PTR_ERR(dentry);
    dir = parent.dentry->d_inode;
    ret =
        dir->i_ops->symlink ? dir->i_ops->symlink(dir, dentry, target) : -EPERM;
    end_creating(&parent, dentry);
    return ret;
}

DEFINE_SYSCALL(linkat, int, oldfd, const char *, uold, int, newfd, const char *,
               unew, unsigned int, flags)
{
    unsigned int lookup = 0;
    char *old __free(kfree) = NULL;
    char *new __free(kfree) = NULL;
    struct path source = {0};
    struct path parent = {0};
    struct dentry *dentry;
    struct inode *inode;
    struct inode *dir;
    int ret;

    if (flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH))
        return -EINVAL;
    if (flags & AT_SYMLINK_FOLLOW)
        lookup |= PATH_FOLLOW;
    if (flags & AT_EMPTY_PATH)
        lookup |= PATH_EMPTY;
    old = get_pathname(uold);
    if (IS_ERR(old))
        return PTR_ERR(move(old));
    new = get_pathname(unew);
    if (IS_ERR(new))
        return PTR_ERR(move(new));
    ret = vfs_lookup(oldfd, old, lookup, 0, &source);
    if (ret)
        return ret;
    dentry = start_create(newfd, new, &parent);
    if (IS_ERR(dentry)) {
        ret = PTR_ERR(dentry);
        goto out;
    }
    inode = source.dentry->d_inode;
    dir = parent.dentry->d_inode;
    if (parent.mnt != source.mnt) {
        ret = -EXDEV;
    } else if (S_ISDIR(inode->i_mode) || !dir->i_ops->link) {
        ret = -EPERM;
    } else {
        mutex_lock(&inode->i_mutex);
        ret = inode->i_nlink ? dir->i_ops->link(source.dentry, dir, dentry)
                             : -ENOENT;
        mutex_unlock(&inode->i_mutex);
    }
    end_creating(&parent, dentry);
out:
    path_put(&source);
    return ret;
}

struct renamedata {
    struct path parent;
    struct path entry;
    struct inode *dir;
    struct inode *inode;
    const char *name;
    size_t len;
    bool slash;
};

static bool is_ancestor(const struct dentry *ancestor,
                        const struct dentry *dentry)
{
    while (dentry != ancestor) {
        if (d_is_root(dentry))
            return false;
        dentry = dentry->d_parent;
    }
    return true;
}

static int resolve_lastname(int dirfd, const char *path,
                            struct renamedata *data)
{
    const char *last;
    size_t len;
    int ret;

    ret = vfs_lookparent(dirfd, path, &data->parent, &last, &len);
    if (ret)
        return ret;
    if (!len || (len == 1 && last[0] == '.') ||
        (len == 2 && last[0] == '.' && last[1] == '.'))
        return -EBUSY;
    data->slash = last[len] == '/';
    data->name = last;
    data->len = len;
    return 0;
}

DEFINE_SYSCALL(renameat2, int, oldfd, const char *, uold, int, newfd,
               const char *, unew, unsigned int, flags)
{
    char *oldpath __free(kfree) = NULL;
    char *newpath __free(kfree) = NULL;
    char *newname __free(kfree) = NULL;
    struct renamedata old = {0};
    struct renamedata new = {0};
    int ret;

    if (flags & ~RENAME_NOREPLACE)
        return -EINVAL;
    oldpath = get_pathname(uold);
    if (IS_ERR(oldpath))
        return PTR_ERR(move(oldpath));
    newpath = get_pathname(unew);
    if (IS_ERR(newpath))
        return PTR_ERR(move(newpath));
    ret = resolve_lastname(oldfd, oldpath, &old);
    if (ret)
        goto out;
    ret = resolve_lastname(newfd, newpath, &new);
    if (ret)
        goto out;

    old.dir = old.parent.dentry->d_inode;
    new.dir = new.parent.dentry->d_inode;
    if (old.parent.mnt != new.parent.mnt) {
        ret = -EXDEV;
        goto out;
    }
    if (!old.dir->i_ops->rename) {
        ret = -EPERM;
        goto out;
    }

    mutex_lock(&mount_mutex);
    if (old.dir == new.dir) {
        mutex_lock(&old.dir->i_mutex);
    } else if (is_ancestor(old.parent.dentry, new.parent.dentry) ||
               (!is_ancestor(new.parent.dentry, old.parent.dentry) &&
                (uintptr_t)old.dir < (uintptr_t)new.dir)) {
        mutex_lock(&old.dir->i_mutex);
        mutex_lock(&new.dir->i_mutex);
    } else {
        mutex_lock(&new.dir->i_mutex);
        mutex_lock(&old.dir->i_mutex);
    }
    ret = vfs_lookone(&old.parent, old.name, old.len, &old.entry);
    if (ret)
        goto dirs;
    ret = vfs_lookone(&new.parent, new.name, new.len, &new.entry);
    if (ret)
        goto dirs;

    old.inode = old.entry.dentry->d_inode;
    new.inode = new.entry.dentry->d_inode;
    if (!old.inode) {
        ret = -ENOENT;
        goto dirs;
    }
    if (old.slash && !S_ISDIR(old.inode->i_mode)) {
        ret = -ENOTDIR;
        goto dirs;
    }
    if (S_ISDIR(old.inode->i_mode)) {
        if (new.inode && !S_ISDIR(new.inode->i_mode)) {
            ret = -ENOTDIR;
            goto dirs;
        }
        if (!new.inode && new.slash) {
            ret = -ENOENT;
            goto dirs;
        }
    } else {
        if (new.slash) {
            ret = -ENOTDIR;
            goto dirs;
        }
        if (new.inode && S_ISDIR(new.inode->i_mode)) {
            ret = -EISDIR;
            goto dirs;
        }
    }
    if (is_mntpoint(&old.entry) || is_mntpoint(&new.entry)) {
        ret = -EBUSY;
        goto dirs;
    }
    if (mnt_readonly(old.parent.mnt)) {
        ret = -EROFS;
        goto dirs;
    }

    if (is_ancestor(old.entry.dentry, new.parent.dentry)) {
        ret = -EINVAL;
        goto dirs;
    }
    if (new.entry.dentry != old.entry.dentry &&
        is_ancestor(new.entry.dentry, old.entry.dentry)) {
        ret = -ENOTEMPTY;
        goto dirs;
    }
    if ((flags & RENAME_NOREPLACE) && new.inode) {
        ret = -EEXIST;
        goto dirs;
    }
    if (old.inode == new.inode) {
        ret = 0;
        goto dirs;
    }

    newname = kmalloc(new.len + 1, ALLOC_WAIT);
    if (!newname) {
        ret = -ENOMEM;
        goto dirs;
    }
    memcpy(newname, new.name, new.len);
    newname[new.len] = '\0';

    if (new.inode && (uintptr_t)new.inode < (uintptr_t)old.inode) {
        mutex_lock(&new.inode->i_mutex);
        mutex_lock(&old.inode->i_mutex);
    } else {
        mutex_lock(&old.inode->i_mutex);
        if (new.inode)
            mutex_lock(&new.inode->i_mutex);
    }
    ret = old.dir->i_ops->rename(old.dir, old.entry.dentry, new.dir,
                                 new.entry.dentry, flags);
    if (!ret)
        d_move(old.entry.dentry, new.entry.dentry, move(newname));
    mutex_unlock(&old.inode->i_mutex);
    if (new.inode)
        mutex_unlock(&new.inode->i_mutex);
dirs:
    mutex_unlock(&old.dir->i_mutex);
    if (new.dir != old.dir)
        mutex_unlock(&new.dir->i_mutex);
    mutex_unlock(&mount_mutex);
out:
    path_put(&old.parent);
    path_put(&old.entry);
    path_put(&new.parent);
    path_put(&new.entry);
    return ret;
}

DEFINE_SYSCALL(readlinkat, int, dirfd, const char *, upath, char *, ubuf, int,
               bufsiz)
{
    char *path __free(kfree) = NULL;
    char *buf __free(kfree) = NULL;
    struct path resolved = {0};
    struct inode *inode;
    ssize_t ret;

    if (bufsiz <= 0)
        return -EINVAL;
    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));
    ret = vfs_lookup(dirfd, path, PATH_EMPTY, 0, &resolved);
    if (ret)
        return ret;
    inode = resolved.dentry->d_inode;
    if (!S_ISLNK(inode->i_mode) || !inode->i_ops->readlink) {
        ret = *path ? -EINVAL : -ENOENT;
        goto out;
    }
    bufsiz = MIN(bufsiz, PATH_MAX);
    buf = kmalloc(bufsiz, ALLOC_WAIT);
    if (!buf) {
        ret = -ENOMEM;
        goto out;
    }
    ret = inode->i_ops->readlink(inode, buf, bufsiz);
    if (ret >= 0)
        vfs_update(&resolved);
    if (ret >= 0 && copy_to_user(ubuf, buf, ret))
        ret = -EFAULT;
out:
    path_put(&resolved);
    return ret;
}

DEFINE_SYSCALL(close, unsigned int, fd)
{
    return fd_close(current->fdtable, fd);
}

static bool flock_acquire_locked(struct file *file, unsigned int op)
{
    struct inode *inode = file->f_inode;

    assert_spin_locked(&inode->i_wait.lock);

    if (file->f_flock_state == op)
        return true;

    if (op == LOCK_SH) {
        if (file->f_flock_state == LOCK_EX) {
            inode->i_flock = 1;
            file->f_flock_state = LOCK_SH;
            wake_up_all_locked(&inode->i_wait);
            return true;
        }
        if (inode->i_flock >= 0) {
            inode->i_flock++;
            file->f_flock_state = LOCK_SH;
            return true;
        }
        return false;
    }

    if (file->f_flock_state == LOCK_SH) {
        if (inode->i_flock == 1) {
            inode->i_flock = -1;
            file->f_flock_state = LOCK_EX;
            return true;
        }
        inode->i_flock--;
        file->f_flock_state = 0;
        if (inode->i_flock <= 1)
            wake_up_all_locked(&inode->i_wait);
        return false;
    }

    if (inode->i_flock == 0) {
        inode->i_flock = -1;
        file->f_flock_state = LOCK_EX;
        return true;
    }
    return false;
}

static int flock_acquire(struct file *file, unsigned int op, bool nonblock)
{
    struct inode *inode = file->f_inode;

    if (nonblock) {
        unsigned long flags;
        bool locked;

        spin_lock_irqsave(&inode->i_wait.lock, flags);
        locked = flock_acquire_locked(file, op);
        spin_unlock_irqrestore(&inode->i_wait.lock, flags);
        return locked ? 0 : -EWOULDBLOCK;
    }

    return wait_event_interruptible(&inode->i_wait,
                                    flock_acquire_locked(file, op));
}

DEFINE_SYSCALL(flock, unsigned int, fd, unsigned int, cmd)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    unsigned int op = cmd & ~LOCK_NB;

    if (!file)
        return -EBADF;
    if (op != LOCK_SH && op != LOCK_EX && op != LOCK_UN)
        return -EINVAL;
    if (op == LOCK_UN) {
        flock_release(file);
        return 0;
    }

    return flock_acquire(file, op, cmd & LOCK_NB);
}

DEFINE_SYSCALL(fcntl, unsigned int, fd, unsigned int, cmd, unsigned long, arg)
{
    struct fdtable *fdt = current->fdtable;
    struct file *file __free(fput) = NULL;

    if (cmd == F_GETFD)
        return fd_get_cloexec(fdt, fd);
    if (cmd == F_SETFD)
        return fd_set_cloexec(fdt, fd, arg & FD_CLOEXEC);

    file = fd_open_raw(fdt, fd);

    if (!file)
        return -EBADF;
    if ((file->f_mode & FMODE_PATH) && cmd != F_DUPFD &&
        cmd != F_DUPFD_CLOEXEC && cmd != F_GETFL)
        return -EBADF;

    switch (cmd) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
        rlim_t limit =
            MIN(proc_rlimit(current->proc, RLIMIT_NOFILE), (rlim_t)NR_OPEN_MAX);
        int newfd;

        if (arg >= limit)
            return -EINVAL;
        newfd = fd_alloc_from(fdt, arg);
        if (newfd < 0)
            return newfd;
        fd_install(fdt, (unsigned long)newfd, move(file),
                   cmd == F_DUPFD_CLOEXEC);
        return newfd;
    }
    case F_GETFL:
        return READ_ONCE(file->f_flags);
    case F_SETFL: {
        unsigned int mask = O_APPEND | O_NONBLOCK;
        unsigned int cur = READ_ONCE(file->f_flags);

        WRITE_ONCE(file->f_flags, (cur & ~mask) | (arg & mask));
        return 0;
    }
    case F_SETPIPE_SZ:
    case F_GETPIPE_SZ:
        return pipe_fcntl(file, cmd, arg);
    default:
        return -EINVAL;
    }
}

DEFINE_SYSCALL(chdir, const char *, upath)
{
    struct path resolved = {0};
    char *path __free(kfree) = NULL;
    struct inode *inode;
    int ret;

    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));

    ret = vfs_look(path, &resolved);
    if (ret)
        return ret;

    inode = resolved.dentry->d_inode;
    if (!S_ISDIR(inode->i_mode)) {
        path_put(&resolved);
        return -ENOTDIR;
    }

    fs_set_cwd(current->fs, move(resolved));
    return 0;
}

DEFINE_SYSCALL(fchdir, unsigned int, fd)
{
    struct file *file __free(fput) = fd_open_raw(current->fdtable, fd);

    if (!file)
        return -EBADF;

    if (!S_ISDIR(file->f_inode->i_mode))
        return -ENOTDIR;

    path_get(&file->f_path);
    fs_set_cwd(current->fs, file->f_path);
    return 0;
}

DEFINE_SYSCALL(getcwd, char *, ubuf, size_t, size)
{
    struct path cwd;
    char *buffer __free(kfree) = NULL;
    char *pos;
    size_t len;

    if (!size)
        return -EINVAL;

    buffer = kmalloc(PATH_MAX, ALLOC_WAIT);
    if (!buffer)
        return -ENOMEM;

    cwd = fs_get_cwd(current->fs);
    pos = dentry_path(&cwd, buffer, PATH_MAX);
    path_put(&cwd);
    if (IS_ERR(pos))
        return PTR_ERR(pos);

    len = (size_t)(buffer + PATH_MAX - pos);
    if (len > size)
        return -ERANGE;
    if (copy_to_user(ubuf, pos, len))
        return -EFAULT;
    return (long)len;
}

static int fill_stat(struct inode *inode, void *ustat)
{
    struct kstat ks = {0};
    struct stat st;
    int ret;

    if (!inode->i_ops->getattr)
        return -EOPNOTSUPP;
    ret = inode->i_ops->getattr(inode, &ks);
    if (ret)
        return ret;

    st = (struct stat){
        .st_dev = ks.dev,
        .st_ino = ks.ino,
        .st_mode = ks.mode,
        .st_nlink = ks.nlink,
        .st_uid = ks.uid,
        .st_gid = ks.gid,
        .st_rdev = ks.rdev,
        .st_size = ks.size,
        .st_blksize = ks.blksize,
        .st_blocks = ks.blocks,
        .st_atime = ks.atime.tv_sec,
        .st_atime_nsec = ks.atime.tv_nsec,
        .st_mtime = ks.mtime.tv_sec,
        .st_mtime_nsec = ks.mtime.tv_nsec,
        .st_ctime = ks.ctime.tv_sec,
        .st_ctime_nsec = ks.ctime.tv_nsec,
    };

    if (copy_to_user(ustat, &st, sizeof(st)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(newfstatat, int, dirfd, const char *, upath, void *, ustat, int,
               flags)
{
    unsigned int lookup = flags & AT_SYMLINK_NOFOLLOW ? 0 : PATH_FOLLOW;
    struct path resolved = {0};
    char *path __free(kfree) = NULL;
    int ret;

    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_EMPTY_PATH))
        return -EINVAL;

    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));

    if ((flags & AT_EMPTY_PATH) && !*path && dirfd != AT_FDCWD) {
        struct file *file __free(fput) = fd_open_raw(current->fdtable, dirfd);

        if (!file)
            return -EBADF;
        return fill_stat(file->f_inode, ustat);
    }

    if (flags & AT_EMPTY_PATH)
        lookup |= PATH_EMPTY;
    ret = vfs_lookup(dirfd, path, lookup, 0, &resolved);
    if (ret)
        return ret;

    ret = fill_stat(resolved.dentry->d_inode, ustat);
    path_put(&resolved);
    return ret;
}

DEFINE_SYSCALL(fstat, unsigned int, fd, void *, ustat)
{
    struct file *file __free(fput) = fd_open_raw(current->fdtable, fd);

    if (!file)
        return -EBADF;

    return fill_stat(file->f_inode, ustat);
}

static int fill_statfs(struct inode *inode, struct mount *mnt, void *ubuf)
{
    struct super_block *sb = inode->i_sb;
    struct statfs st = {0};
    unsigned int flags = mnt ? mnt_flags(mnt) : 0;
    int ret;

    if (!sb->s_ops->statfs)
        return -ENOSYS;
    ret = sb->s_ops->statfs(sb, &st);
    if (ret)
        return ret;
    if (!st.f_frsize)
        st.f_frsize = st.f_bsize;
    st.f_flags |= flags & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC |
                           MS_NOATIME | MS_NODIRATIME);
    if (sb_readonly(sb))
        st.f_flags |= ST_RDONLY;
    if (flags & MS_RELATIME)
        st.f_flags |= ST_RELATIME;
    st.f_flags |= ST_VALID;

    if (copy_to_user(ubuf, &st, sizeof(st)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(statfs, const char *, upath, void *, ubuf)
{
    struct path resolved = {0};
    char *path __free(kfree) = NULL;
    int ret;

    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));

    ret = vfs_look(path, &resolved);
    if (ret)
        return ret;

    ret = fill_statfs(resolved.dentry->d_inode, resolved.mnt, ubuf);
    path_put(&resolved);
    return ret;
}

DEFINE_SYSCALL(fstatfs, unsigned int, fd, void *, ubuf)
{
    struct file *file __free(fput) = fd_open_raw(current->fdtable, fd);

    if (!file)
        return -EBADF;

    return fill_statfs(file->f_inode, file->f_path.mnt, ubuf);
}

DEFINE_SYSCALL(ftruncate, unsigned int, fd, loff_t, len)
{
    struct iattr attr = {.ia_valid = ATTR_SIZE | ATTR_MTIME | ATTR_CTIME,
                         .ia_size = len};
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    struct inode *inode;

    if (len < 0)
        return -EINVAL;
    if (!file)
        return -EBADF;
    inode = file->f_inode;

    if (!S_ISREG(inode->i_mode) || !FILE_WRITE(file))
        return -EINVAL;
    return vfs_setattr(&file->f_path, &attr);
}

DEFINE_SYSCALL(fsync, unsigned int, fd)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);

    if (!file)
        return -EBADF;

    if (!file->f_ops->fsync)
        return -EINVAL;

    return file->f_ops->fsync(file);
}

DEFINE_SYSCALL(lseek, unsigned int, fd, loff_t, offset, int, whence)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);

    if (!file)
        return -EBADF;
    if (!(file->f_mode & FMODE_LSEEK))
        return -ESPIPE;
    return file->f_ops->llseek(file, offset, whence);
}

struct getdents_ctx {
    struct dirctx ctx;
    char *buf;
    size_t count;
    size_t done;
    int error;
};

static bool filldir64(struct dirctx *ctx, const char *name, int namelen,
                      loff_t offset, u64 ino, unsigned type)
{
    struct getdents_ctx *d = container_of(ctx, struct getdents_ctx, ctx);
    char buffer[ALIGN_UP(offsetof(struct dirent64, d_name) + VFS_NAME_MAX + 1,
                         8)];
    struct dirent64 *dirent = (struct dirent64 *)buffer;
    size_t reclen;

    if (namelen < 0 || namelen > VFS_NAME_MAX) {
        d->error = -EIO;
        return false;
    }

    reclen = ALIGN_UP(offsetof(struct dirent64, d_name) + namelen + 1, 8);
    if (reclen > d->count - d->done) {
        d->error = -EINVAL;
        return false;
    }

    dirent->d_ino = ino;
    dirent->d_off = offset;
    dirent->d_reclen = (uint16_t)reclen;
    dirent->d_type = (uint8_t)type;
    memcpy(dirent->d_name, name, namelen);
    memset(dirent->d_name + namelen, 0,
           reclen - offsetof(struct dirent64, d_name) - namelen);

    if (copy_to_user(d->buf + d->done, buffer, reclen)) {
        d->error = -EFAULT;
        return false;
    }

    d->done += reclen;
    return true;
}

DEFINE_SYSCALL(getdents64, unsigned int, fd, char *, ubuf, size_t, count)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    struct getdents_ctx d = {0};
    int ret;

    if (!file)
        return -EBADF;
    if (!file->f_ops->readdir)
        return -ENOTDIR;

    ret = mutex_lock_interruptible(&file->f_pos_lock);
    if (ret)
        return ret;

    d.ctx.actor = filldir64;
    d.ctx.pos = file->f_pos;
    d.buf = ubuf;
    d.count = count;

    ret = file->f_ops->readdir(file, &d.ctx);
    file->f_pos = d.ctx.pos;
    mutex_unlock(&file->f_pos_lock);
    if (d.done || !ret)
        vfs_update(&file->f_path);

    /*
     * Copied entries win over any error: f_pos already moved past them, so
     * reporting the error instead of the byte count would lose them.
     */
    if (d.done)
        return (long)d.done;
    if (ret)
        return ret;
    return d.error;
}

DEFINE_SYSCALL(ioctl, unsigned int, fd, unsigned int, cmd, unsigned long, arg)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);

    if (!file)
        return -EBADF;
    if (!file->f_ops->ioctl)
        return -ENOTTY;
    return file->f_ops->ioctl(file, cmd, arg);
}

static ssize_t file_io(struct file *file, struct kiov *iov, bool write)
{
    struct kiocb iocb = {.file = file};
    bool lock = file->f_mode & FMODE_ATOMIC;
    ssize_t ret;

    if (write)
        iocb.flags = kiocb_flags(file);
    if (file->f_mode & FMODE_STREAM)
        return write ? vfs_write(&iocb, iov) : vfs_read(&iocb, iov);

    if (lock) {
        ret = mutex_lock_interruptible(&file->f_pos_lock);
        if (ret)
            return ret;
    }
    iocb.pos = READ_ONCE(file->f_pos);
    ret = write ? vfs_write(&iocb, iov) : vfs_read(&iocb, iov);
    if (ret > 0)
        WRITE_ONCE(file->f_pos, iocb.pos);
    if (lock)
        mutex_unlock(&file->f_pos_lock);
    return ret;
}

DEFINE_SYSCALL(read, unsigned int, fd, void *, buffer, size_t, len)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    size_t count = MIN_T(size_t, len, SSIZE_MAX);
    struct iovec vec = {.iov_base = buffer, .iov_len = count};
    struct kiov iov;

    if (!file || !FILE_READ(file))
        return -EBADF;
    kiov_init(&iov, &vec, 1, count, true);
    return file_io(file, &iov, false);
}

DEFINE_SYSCALL(pread64, unsigned int, fd, void *, buffer, size_t, len, loff_t,
               offset)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    struct kiocb iocb = {.file = file, .pos = offset};
    size_t count = MIN_T(size_t, len, SSIZE_MAX);
    struct iovec vec = {.iov_base = buffer, .iov_len = count};
    struct kiov iov;

    if (offset < 0)
        return -EINVAL;
    if (!file || !FILE_READ(file))
        return -EBADF;
    if (!(file->f_mode & FMODE_PREAD))
        return -ESPIPE;

    kiov_init(&iov, &vec, 1, count, true);
    return vfs_read(&iocb, &iov);
}

DEFINE_SYSCALL(write, unsigned int, fd, void *, buffer, size_t, len)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    size_t count = MIN_T(size_t, len, SSIZE_MAX);
    struct iovec vec = {.iov_base = buffer, .iov_len = count};
    struct kiov iov;

    if (!file || !FILE_WRITE(file))
        return -EBADF;
    kiov_init(&iov, &vec, 1, count, true);
    return file_io(file, &iov, true);
}

DEFINE_SYSCALL(pwrite64, unsigned int, fd, void *, buffer, size_t, len, loff_t,
               offset)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    struct kiocb iocb = {.file = file, .pos = offset};
    size_t count = MIN_T(size_t, len, SSIZE_MAX);
    struct iovec vec = {.iov_base = buffer, .iov_len = count};
    struct kiov iov;

    if (offset < 0)
        return -EINVAL;
    if (!file || !FILE_WRITE(file))
        return -EBADF;
    if (!(file->f_mode & FMODE_PWRITE))
        return -ESPIPE;

    iocb.flags = kiocb_flags(file);
    kiov_init(&iov, &vec, 1, count, true);
    return vfs_write(&iocb, &iov);
}

DEFINE_SYSCALL(readv, unsigned int, fd, const struct iovec *, uvec, int, nr)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    struct iovec fast[KIOV_FASTIOV];
    struct iovec *vec __free(kfree) = NULL;
    struct kiov iov;
    int ret;

    if (!file || !FILE_READ(file))
        return -EBADF;
    if (nr < 0 || nr > UIO_MAXIOV)
        return -EINVAL;
    ret = kiov_import(uvec, nr, fast, ARRLEN(fast), &vec, &iov);
    if (ret)
        return ret;
    return file_io(file, &iov, false);
}

DEFINE_SYSCALL(writev, unsigned int, fd, const struct iovec *, uvec, int, nr)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);
    struct iovec fast[KIOV_FASTIOV];
    struct iovec *vec __free(kfree) = NULL;
    struct kiov iov;
    int ret;

    if (!file || !FILE_WRITE(file))
        return -EBADF;
    if (nr < 0 || nr > UIO_MAXIOV)
        return -EINVAL;
    ret = kiov_import(uvec, nr, fast, ARRLEN(fast), &vec, &iov);
    if (ret)
        return ret;
    return file_io(file, &iov, true);
}

DEFINE_SYSCALL(faccessat, int, dirfd, const char *, upath, int, mode)
{
    struct path resolved = {0};
    char *path __free(kfree) = NULL;
    int ret;

    if (mode & ~S_IRWXO)
        return -EINVAL;
    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));

    ret = vfs_lookup(dirfd, path, PATH_FOLLOW, 0, &resolved);
    if (ret)
        return ret;

    path_put(&resolved);
    return 0;
}

static int setattr_fd(unsigned int fd, struct iattr *attr)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);

    if (!file)
        return -EBADF;
    if (!file->f_path.dentry)
        return -EOPNOTSUPP;
    return vfs_setattr(&file->f_path, attr);
}

static int setattr_at(int dirfd, const char *upath, unsigned int lookup,
                      struct iattr *attr)
{
    struct path resolved = {0};
    char *path __free(kfree) = get_pathname(upath);
    int ret;

    if (IS_ERR(path))
        return PTR_ERR(move(path));
    ret = vfs_lookup(dirfd, path, lookup, 0, &resolved);
    if (ret)
        return ret;
    ret = vfs_setattr(&resolved, attr);
    path_put(&resolved);
    return ret;
}

DEFINE_SYSCALL(fchmod, unsigned int, fd, umode_t, mode)
{
    struct iattr attr = {.ia_valid = ATTR_MODE | ATTR_CTIME, .ia_mode = mode};

    return setattr_fd(fd, &attr);
}

DEFINE_SYSCALL(fchmodat, int, dirfd, const char *, upath, umode_t, mode)
{
    struct iattr attr = {.ia_valid = ATTR_MODE | ATTR_CTIME, .ia_mode = mode};

    return setattr_at(dirfd, upath, PATH_FOLLOW, &attr);
}

DEFINE_SYSCALL(fchownat, int, dirfd, const char *, upath, uint32_t, uid,
               uint32_t, gid, int, flags)
{
    unsigned int lookup = flags & AT_SYMLINK_NOFOLLOW ? 0 : PATH_FOLLOW;
    struct path resolved = {0};
    char *path __free(kfree) = NULL;
    int ret;

    (void)uid;
    (void)gid;

    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
        return -EINVAL;
    if (flags & AT_EMPTY_PATH)
        lookup |= PATH_EMPTY;

    path = get_pathname(upath);
    if (IS_ERR(path))
        return PTR_ERR(move(path));

    ret = vfs_lookup(dirfd, path, lookup, 0, &resolved);
    if (ret)
        return ret;

    path_put(&resolved);
    return 0;
}

DEFINE_SYSCALL(fchown, int, fd)
{
    struct file *file __free(fput) = fd_open(current->fdtable, fd);

    return file ? 0 : -EBADF;
}

static bool valid_utime(int64_t nsec)
{
    return nsec == UTIME_NOW || nsec == UTIME_OMIT ||
           (uint64_t)nsec < NSEC_PER_SEC;
}

DEFINE_SYSCALL(utimensat, int, dirfd, const char *, upath,
               const struct timespec64 *, times, int, flags)
{
    struct iattr attr = {.ia_valid = ATTR_ATIME | ATTR_MTIME | ATTR_CTIME};
    unsigned int lookup = flags & AT_SYMLINK_NOFOLLOW ? 0 : PATH_FOLLOW;

    if (times) {
        struct timespec64 ts[2];

        if (copy_from_user(ts, times, sizeof(ts)))
            return -EFAULT;
        if (!valid_utime(ts[0].tv_nsec) || !valid_utime(ts[1].tv_nsec))
            return -EINVAL;
        if (ts[0].tv_nsec == UTIME_OMIT)
            attr.ia_valid &= ~ATTR_ATIME;
        else if (ts[0].tv_nsec != UTIME_NOW) {
            attr.ia_valid |= ATTR_ATIME_SET;
            attr.ia_atime = ts[0];
        }
        if (ts[1].tv_nsec == UTIME_OMIT)
            attr.ia_valid &= ~ATTR_MTIME;
        else if (ts[1].tv_nsec != UTIME_NOW) {
            attr.ia_valid |= ATTR_MTIME_SET;
            attr.ia_mtime = ts[1];
        }
        if (!(attr.ia_valid & (ATTR_ATIME | ATTR_MTIME)))
            return 0;
    }
    if (!upath && dirfd != AT_FDCWD)
        return flags ? -EINVAL : setattr_fd(dirfd, &attr);
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
        return -EINVAL;
    if (flags & AT_EMPTY_PATH)
        lookup |= PATH_EMPTY;
    return setattr_at(dirfd, upath, lookup, &attr);
}
