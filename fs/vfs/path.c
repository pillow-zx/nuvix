#include <nuvix/errno.h>
#include <nuvix/fdtable.h>
#include <nuvix/fs.h>
#include <nuvix/macro.h>
#include <nuvix/path.h>
#include <nuvix/alloc.h>
#include <nuvix/string.h>
#include <nuvix/task.h>
#include <nuvix/vfs.h>

#define MAX_SYMLINKS 40

void path_get(const struct path *path)
{
    if (path->dentry) {
        dget(path->dentry);
        refcount_inc(&path->mnt->refs);
    }
}

void path_put(struct path *path)
{
    if (path->dentry) {
        dput(path->dentry);
        mnt_put(path->mnt);
    }
    *path = (struct path){0};
}

struct fs_struct *fs_alloc(void)
{
    struct fs_struct *fs = kmalloc(sizeof(*fs), ALLOC_WAIT | ALLOC_ZERO);

    if (!fs)
        return NULL;
    refcount_set(&fs->refs, 1);
    spin_lock_init(&fs->lock);
    fs->umask = 0022;
    return fs;
}

struct fs_struct *fs_clone(struct fs_struct *src)
{
    struct fs_struct *fs = fs_alloc();

    if (fs) {
        spin_lock(&src->lock);
        fs->cwd = src->cwd;
        path_get(&fs->cwd);
        fs->umask = src->umask;
        spin_unlock(&src->lock);
    }
    return fs;
}

void fs_get(struct fs_struct *fs)
{
    refcount_inc(&fs->refs);
}

void fs_put(struct fs_struct *fs)
{
    if (!fs || !refcount_dec_and_test(&fs->refs))
        return;
    path_put(&fs->cwd);
    kfree(fs);
}

struct path fs_get_cwd(struct fs_struct *fs)
{
    struct path cwd;

    spin_lock(&fs->lock);
    cwd = fs->cwd;
    path_get(&cwd);
    spin_unlock(&fs->lock);
    return cwd;
}

void fs_set_cwd(struct fs_struct *fs, struct path cwd)
{
    struct path old;

    spin_lock(&fs->lock);
    old = fs->cwd;
    fs->cwd = cwd;
    spin_unlock(&fs->lock);
    path_put(&old);
}

static struct path path_parent(struct path base)
{
    struct dentry *parent = dget_parent(base.dentry);

    if (!parent) {
        path_get(&base);
        return base;
    }
    refcount_inc(&base.mnt->refs);
    return (struct path){.mnt = base.mnt, .dentry = parent};
}

int vfs_lookone(const struct path *base, const char *name, size_t len,
                struct path *result)
{
    struct dentry *dentry;
    struct dentry *found;
    struct inode *dir = base->dentry->d_inode;

    Assert(dir && S_ISDIR(dir->i_mode),
           "locked lookup requires a positive directory\n");
    assert_mutex_locked(&dir->i_mutex);

    if (len == 1 && name[0] == '.') {
        path_get(base);
        *result = *base;
        return 0;
    }

    if (len == 2 && name[0] == '.' && name[1] == '.') {
        *result = path_parent(*base);
        return 0;
    }

    if (!dir->i_nlink)
        return -ENOENT;
    if (!dir->i_ops->lookup)
        return -EOPNOTSUPP;

    found = dcache_find(base->dentry, name, len);
    if (found) {
        if (!found->d_ops || !found->d_ops->d_revalidate ||
            found->d_ops->d_revalidate(found))
            goto out;
        dcache_drop(found);
        dput(found);
    }

    dentry = d_alloc(base->dentry, name, len);
    if (IS_ERR(dentry)) {
        found = dentry;
        goto out;
    }

    found = dir->i_ops->lookup(dir, dentry);
    if (IS_ERR(found)) {
        dput(dentry);
        goto out;
    }
    found = dcache_insert(found);

out:
    if (IS_ERR(found))
        return PTR_ERR(found);
    refcount_inc(&base->mnt->refs);
    *result = (struct path){.mnt = base->mnt, .dentry = found};
    return 0;
}

static int path_start(int dirfd, const char *name, struct path *result)
{
    struct file *file __free(fput) = NULL;

    if (*name == '/')
        return vfs_get_root(result);
    if (dirfd == AT_FDCWD) {
        if (!current->fs)
            return -ENOENT;
        *result = fs_get_cwd(current->fs);
        return 0;
    }
    file = fd_open_raw(current->fdtable, dirfd);
    if (!file)
        return -EBADF;
    if (!file->f_path.dentry)
        return *name ? -ENOTDIR : -ENOENT;
    if (*name && !S_ISDIR(file->f_path.dentry->d_inode->i_mode))
        return -ENOTDIR;
    *result = file->f_path;
    path_get(result);
    return 0;
}

static int lookup_component(const struct path *base, const char *name,
                            size_t len, unsigned int flags, umode_t mode,
                            struct path *next)
{
    struct inode *dir = base->dentry->d_inode;
    int ret = vfs_lookone(base, name, len, next);

    if (ret)
        return ret;
    if (next->dentry->d_inode)
        return flags & PATH_EXCL ? -EEXIST : 0;
    if (!(flags & PATH_CREATE))
        return -ENOENT;
    if (mnt_readonly(base->mnt))
        return -EROFS;
    if (!dir->i_ops->create)
        return -EACCES;
    return dir->i_ops->create(dir, next->dentry, mode);
}

int vfs_lookup(int dirfd, const char *path, unsigned int flags, umode_t mode,
               struct path *result)
{
    struct path cur = {0};
    struct path next = {0};
    char *pending __free(kfree) = NULL;
    char *link __free(kfree) = NULL;
    const char *cursor;
    unsigned int links = 0;
    int ret;

    if (!*path && !(flags & PATH_EMPTY))
        return -ENOENT;
    ret = path_start(dirfd, path, &cur);
    if (ret)
        return ret;
    cursor = path;

    for (;;) {
        struct inode *dir = cur.dentry->d_inode;
        const char *tail;
        const char *end;
        size_t len;
        bool slash;
        bool last;

        while (*cursor == '/')
            cursor++;
        if (!*cursor)
            break;
        tail = cursor;
        while (*tail && *tail != '/')
            tail++;
        len = tail - cursor;
        if (len > VFS_NAME_MAX) {
            ret = -ENAMETOOLONG;
            goto out;
        }
        slash = *tail == '/';
        end = tail;
        while (*end == '/')
            end++;
        last = !*end;
        if (last && slash && (flags & PATH_CREATE)) {
            ret = -EISDIR;
            goto out;
        }
        if (len == 2 && cursor[0] == '.' && cursor[1] == '.' &&
            cur.dentry == cur.mnt->sb->s_root && cur.mnt->parent) {
            struct path base = cur;

            while (base.dentry == base.mnt->sb->s_root && base.mnt->parent) {
                base.dentry = base.mnt->mntpoint;
                base.mnt = base.mnt->parent;
            }
            next = path_parent(base);
            ret = last && (flags & PATH_EXCL) ? -EEXIST : 0;
        } else {
            mutex_lock(&dir->i_mutex);
            ret = lookup_component(&cur, cursor, len, last ? flags : 0, mode,
                                   &next);
            mutex_unlock(&dir->i_mutex);
        }
        if (ret)
            goto out;
        if (!next.dentry->d_inode) {
            ret = -ENOENT;
            goto out;
        }
        if (!(len == 1 && cursor[0] == '.'))
            vfs_follow_mount(&next);
        if (S_ISLNK(next.dentry->d_inode->i_mode) &&
            (slash || (flags & PATH_FOLLOW))) {
            struct inode *inode = next.dentry->d_inode;
            ssize_t nr;
            size_t rest = strlen(tail);

            if (++links > MAX_SYMLINKS) {
                ret = -ELOOP;
                goto out;
            }
            if (!inode->i_ops->readlink) {
                ret = -EOPNOTSUPP;
                goto out;
            }
            if (!link) {
                link = kmalloc(PATH_MAX, ALLOC_WAIT);
                if (!link) {
                    ret = -ENOMEM;
                    goto out;
                }
            }
            nr = inode->i_ops->readlink(inode, link, PATH_MAX - 1);
            if (nr > 0)
                vfs_update(&next);
            if (nr <= 0) {
                ret = nr ? nr : -ENOENT;
                goto out;
            }
            if ((size_t)nr + rest >= PATH_MAX) {
                ret = -ENAMETOOLONG;
                goto out;
            }
            if (!pending) {
                pending = kmalloc(PATH_MAX, ALLOC_WAIT);
                if (!pending) {
                    ret = -ENOMEM;
                    goto out;
                }
            }
            memmove(pending + nr, tail, rest + 1);
            memcpy(pending, link, nr);
            path_put(&next);
            if (*pending == '/') {
                path_put(&cur);
                ret = vfs_get_root(&cur);
                if (ret)
                    goto out;
            }
            cursor = pending;
            continue;
        }
        path_put(&cur);
        cur = move(next);
        if (slash && !S_ISDIR(cur.dentry->d_inode->i_mode)) {
            ret = -ENOTDIR;
            goto out;
        }
        cursor = tail;
    }
    *result = move(cur);
    ret = 0;
out:
    path_put(&next);
    path_put(&cur);
    return ret;
}

int vfs_lookparent(int dirfd, const char *path, struct path *parent,
                   const char **name, size_t *len)
{
    char *prefix __free(kfree) = NULL;
    const char *end;
    const char *start;
    size_t size = strlen(path);

    if (!size)
        return -ENOENT;
    end = path + size;
    while (end > path && end[-1] == '/')
        end--;
    start = end;
    while (start > path && start[-1] != '/')
        start--;
    *name = start;
    *len = end - start;
    if (*len > VFS_NAME_MAX)
        return -ENAMETOOLONG;
    if (start == path)
        return path_start(dirfd, path, parent);

    size = start - path;
    prefix = kmalloc(size + 1, ALLOC_WAIT);
    if (!prefix)
        return -ENOMEM;
    memcpy(prefix, path, size);
    prefix[size] = '\0';
    return vfs_lookup(dirfd, prefix, PATH_FOLLOW, 0, parent);
}
