#include <nuvix/assert.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/alloc.h>
#include <nuvix/string.h>

#include "tmpfs.h"

static struct tmpfs_dirent *
tmpfs_find_dirent(struct inode *dir, const char *name, unsigned int len)
{
    struct tmpfs_inode *ti = tmpfs_i(dir);
    struct tmpfs_dirent *de;

    assert_mutex_locked(&dir->i_mutex);
    list_for_each_entry (de, &ti->dir.entries, list) {
        if (de->namelen == len && !memcmp(de->name, name, len))
            return de;
    }
    return NULL;
}

static int tmpfs_add_dirent(struct inode *dir, const char *name,
                            unsigned int len, struct inode *inode)
{
    struct tmpfs_dirent *de;

    assert_mutex_locked(&dir->i_mutex);
    de = kmalloc(sizeof(*de) + len + 1, ALLOC_WAIT);
    if (!de)
        return -ENOMEM;

    ihold(inode);
    de->inode = inode;
    de->namelen = len;
    memcpy(de->name, name, len);
    de->name[len] = '\0';
    list_add_tail(&de->list, &tmpfs_i(dir)->dir.entries);
    inode_update(dir, ATTR_MTIME | ATTR_CTIME);
    return 0;
}

static void tmpfs_remove_dirent(struct tmpfs_dirent *de)
{
    list_del(&de->list);
    iput(de->inode);
    kfree(de);
}

void tmpfs_free_dir_entries(struct inode *dir)
{
    struct tmpfs_inode *ti = tmpfs_i(dir);
    struct tmpfs_dirent *de;
    struct tmpfs_dirent *next;

    list_for_each_entry_safe (de, next, &ti->dir.entries, list)
        tmpfs_remove_dirent(de);
}

static struct dentry *tmpfs_lookup(struct inode *dir, struct dentry *dentry)
{
    struct tmpfs_dirent *de;

    assert_mutex_locked(&dir->i_mutex);
    de = tmpfs_find_dirent(dir, dentry->d_name, dentry->d_nlen);
    if (!de)
        return dentry;

    ihold(de->inode);
    dentry->d_inode = de->inode;
    return dentry;
}

static int tmpfs_create(struct inode *dir, struct dentry *dentry, umode_t mode)
{
    struct inode *inode __free(iput) = NULL;
    int ret;

    assert_mutex_locked(&dir->i_mutex);
    inode = tmpfs_new_inode(dir->i_sb, S_IFREG | mode, 0);
    if (IS_ERR(inode))
        return PTR_ERR(move(inode));

    ret = tmpfs_add_dirent(dir, dentry->d_name, dentry->d_nlen, inode);
    if (!ret)
        dentry->d_inode = move(inode);
    return ret;
}

static int tmpfs_mknod(struct inode *dir, struct dentry *dentry, umode_t mode,
                       dev_t dev)
{
    struct inode *inode __free(iput) = NULL;
    int ret;

    assert_mutex_locked(&dir->i_mutex);
    inode = tmpfs_new_inode(dir->i_sb, mode, dev);
    if (IS_ERR(inode))
        return PTR_ERR(move(inode));

    ret = tmpfs_add_dirent(dir, dentry->d_name, dentry->d_nlen, inode);
    if (!ret)
        dentry->d_inode = move(inode);
    return ret;
}

static struct dentry *tmpfs_mkdir(struct inode *dir, struct dentry *dentry,
                                  umode_t mode)
{
    struct inode *inode __free(iput) = NULL;
    int ret;

    assert_mutex_locked(&dir->i_mutex);
    inode = tmpfs_new_inode(dir->i_sb, S_IFDIR | mode, 0);
    if (IS_ERR(inode))
        return ERR_PTR(PTR_ERR(move(inode)));

    inode->i_nlink = 2;
    tmpfs_i(inode)->dir.parent = dir;
    ret = tmpfs_add_dirent(dir, dentry->d_name, dentry->d_nlen, inode);
    if (ret)
        return ERR_PTR(ret);

    dir->i_nlink++;
    dentry->d_inode = move(inode);
    return dentry;
}

static int tmpfs_unlink(struct inode *dir, struct dentry *dentry)
{
    struct inode *inode = dentry->d_inode;
    struct tmpfs_dirent *de;

    assert_mutex_locked(&dir->i_mutex);
    assert_mutex_locked(&inode->i_mutex);
    de = tmpfs_find_dirent(dir, dentry->d_name, dentry->d_nlen);
    if (WARN(!de, "missing tmpfs dirent on unlink\n"))
        return -ENOENT;

    inode->i_nlink--;
    inode_update(dir, ATTR_MTIME | ATTR_CTIME);
    inode_update(inode, ATTR_CTIME);
    tmpfs_remove_dirent(de);
    return 0;
}

static int tmpfs_rmdir(struct inode *dir, struct dentry *dentry)
{
    struct inode *inode = dentry->d_inode;
    struct tmpfs_dirent *de;

    assert_mutex_locked(&dir->i_mutex);
    assert_mutex_locked(&inode->i_mutex);
    if (!list_empty(&tmpfs_i(inode)->dir.entries))
        return -ENOTEMPTY;

    de = tmpfs_find_dirent(dir, dentry->d_name, dentry->d_nlen);
    if (WARN(!de, "missing tmpfs dirent on rmdir\n"))
        return -ENOENT;

    inode->i_nlink = 0;
    dir->i_nlink--;
    inode_update(dir, ATTR_MTIME | ATTR_CTIME);
    inode_update(inode, ATTR_CTIME);
    tmpfs_remove_dirent(de);
    return 0;
}

static int tmpfs_symlink(struct inode *dir, struct dentry *dentry,
                         const char *target)
{
    struct inode *inode __free(iput) = NULL;
    size_t len = strlen(target);
    char *copy;
    int ret;

    assert_mutex_locked(&dir->i_mutex);
    if (len >= PAGE_SIZE)
        return -ENAMETOOLONG;

    inode = tmpfs_new_inode(dir->i_sb, S_IFLNK | 0777, 0);
    if (IS_ERR(inode))
        return PTR_ERR(move(inode));

    copy = kmalloc(len + 1, ALLOC_WAIT);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, target, len + 1);
    tmpfs_i(inode)->target = copy;
    inode->i_size = (loff_t)len;

    ret = tmpfs_add_dirent(dir, dentry->d_name, dentry->d_nlen, inode);
    if (!ret)
        dentry->d_inode = move(inode);
    return ret;
}

static ssize_t tmpfs_readlink(struct inode *inode, char *buf, size_t len)
{
    ssize_t ret;

    mutex_lock(&inode->i_mutex);
    len = MIN(len, (size_t)inode->i_size);
    memcpy(buf, tmpfs_i(inode)->target, len);
    ret = (ssize_t)len;
    mutex_unlock(&inode->i_mutex);
    return ret;
}

static int tmpfs_link(struct dentry *old_dentry, struct inode *dir,
                      struct dentry *dentry)
{
    struct inode *inode = old_dentry->d_inode;
    int ret;

    assert_mutex_locked(&dir->i_mutex);
    assert_mutex_locked(&inode->i_mutex);
    ret = tmpfs_add_dirent(dir, dentry->d_name, dentry->d_nlen, inode);
    if (ret)
        return ret;

    inode->i_nlink++;
    inode_update(inode, ATTR_CTIME);
    ihold(inode);
    dentry->d_inode = inode;
    return 0;
}

static int tmpfs_rename(struct inode *old_dir, struct dentry *old_dentry,
                        struct inode *new_dir, struct dentry *new_dentry,
                        unsigned int flags)
{
    struct inode *inode = old_dentry->d_inode;
    struct inode *victim = new_dentry->d_inode;
    struct tmpfs_dirent *old_de;
    struct tmpfs_dirent *new_de = NULL;
    bool is_dir = S_ISDIR(inode->i_mode);
    int ret;

    assert_mutex_locked(&old_dir->i_mutex);
    assert_mutex_locked(&new_dir->i_mutex);
    assert_mutex_locked(&inode->i_mutex);
    if (victim)
        assert_mutex_locked(&victim->i_mutex);
    (void)flags;

    if (is_dir && victim && !list_empty(&tmpfs_i(victim)->dir.entries))
        return -ENOTEMPTY;

    old_de = tmpfs_find_dirent(old_dir, old_dentry->d_name, old_dentry->d_nlen);
    if (WARN(!old_de, "missing tmpfs source dirent on rename\n"))
        return -ENOENT;

    if (victim) {
        new_de =
            tmpfs_find_dirent(new_dir, new_dentry->d_name, new_dentry->d_nlen);
        if (WARN(!new_de, "missing tmpfs target dirent on rename\n"))
            return -ENOENT;
        ihold(inode);
        new_de->inode = inode;
        if (is_dir)
            victim->i_nlink = 0;
        else
            victim->i_nlink--;
        inode_update(victim, ATTR_CTIME);
        inode_update(new_dir, ATTR_MTIME | ATTR_CTIME);
        iput(victim);
    } else {
        ret = tmpfs_add_dirent(new_dir, new_dentry->d_name, new_dentry->d_nlen,
                               inode);
        if (ret)
            return ret;
    }

    inode_update(inode, ATTR_CTIME);
    if (old_dir != new_dir)
        inode_update(old_dir, ATTR_MTIME | ATTR_CTIME);
    tmpfs_remove_dirent(old_de);
    if (is_dir) {
        if (old_dir != new_dir) {
            tmpfs_i(inode)->dir.parent = new_dir;
            if (!victim)
                new_dir->i_nlink++;
        }
        if (old_dir != new_dir || victim)
            old_dir->i_nlink--;
    }
    return 0;
}

static int tmpfs_readdir(struct file *file, struct dirctx *ctx)
{
    struct inode *inode = file->f_path.dentry->d_inode;
    struct tmpfs_inode *ti = tmpfs_i(inode);
    struct tmpfs_dirent *de;
    loff_t idx = 2;

    mutex_lock(&inode->i_mutex);
    if (ctx->pos == 0) {
        if (!dir_emit(ctx, ".", 1, 1, inode->i_ino, DT_DIR))
            goto out;
        ctx->pos = 1;
    }
    if (ctx->pos == 1) {
        if (!dir_emit(ctx, "..", 2, 2, ti->dir.parent->i_ino, DT_DIR))
            goto out;
        ctx->pos = 2;
    }
    list_for_each_entry (de, &ti->dir.entries, list) {
        if (idx >= ctx->pos) {
            unsigned int type = (de->inode->i_mode & S_IFMT) >> 12;

            if (!dir_emit(ctx, de->name, (int)de->namelen, idx + 1,
                          de->inode->i_ino, type))
                break;
            ctx->pos = idx + 1;
        }
        idx++;
    }
out:
    mutex_unlock(&inode->i_mutex);
    return 0;
}

const struct inode_operations tmpfs_dir_inode_operations = {
    .lookup = tmpfs_lookup,
    .getattr = simple_getattr,
    .setattr = tmpfs_setattr,
    .create = tmpfs_create,
    .mknod = tmpfs_mknod,
    .mkdir = tmpfs_mkdir,
    .unlink = tmpfs_unlink,
    .rmdir = tmpfs_rmdir,
    .symlink = tmpfs_symlink,
    .link = tmpfs_link,
    .rename = tmpfs_rename,
};

const struct inode_operations tmpfs_symlink_inode_operations = {
    .getattr = simple_getattr,
    .setattr = tmpfs_setattr,
    .readlink = tmpfs_readlink,
};

const struct file_operations tmpfs_dir_operations = {
    .llseek = generic_llseek,
    .readdir = tmpfs_readdir,
    .fsync = noop_fsync,
};
