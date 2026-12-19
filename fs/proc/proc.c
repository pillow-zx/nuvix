#include <nuvix/alloc.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/list.h>
#include <nuvix/macro.h>
#include <nuvix/module.h>
#include <nuvix/pid.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>
#include "proc.h"

#define PROC_SUPER_MAGIC 0x9fa0

struct procfs_entry {
    uint64_t ino;
    umode_t mode;
    struct procfs_entry *parent;
    struct list_head sibling;
    struct list_head children;
    const struct inode_operations *iops;
    const struct file_operations *fops;
    proc_show_fn show;
    void *data;
    char name[];
};

static const struct inode_operations procfs_dir_iops;
static const struct file_operations procfs_dir_fops;
static const struct file_operations procfs_file_fops;

const struct inode_operations procfs_file_iops = {
    .getattr = simple_getattr,
};

static DEFINE_SPINLOCK(procfs_lock);
static uint64_t proc_nextino = PROC_FIRST_INO;

static struct procfs_entry procfs_root = {
    .ino = PROC_ROOT_INO,
    .mode = S_IFDIR | 0555,
    .children = LIST_INIT_HEAD(procfs_root.children),
    .iops = &procfs_dir_iops,
    .fops = &procfs_dir_fops,
};

static int procfs_file_open(struct file *file)
{
    struct procfs_entry *pde = proc_i(file->f_inode)->pde;

    return procfs_open(file, pde->show, pde->data);
}

static const struct file_operations procfs_file_fops = {
    .open = procfs_file_open,
    .llseek = generic_llseek,
    .read = procfs_read,
    .release = procfs_release,
};

static bool procfs_valid_name(const char *name)
{
    if (!name || !name[0])
        return false;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return false;
    for (const char *p = name; *p; ++p) {
        if (*p == '/')
            return false;
    }
    return true;
}

static struct procfs_entry *procfs_alloc_entry(const char *name, umode_t mode)
{
    struct procfs_entry *pde;
    size_t namelen;

    if (!procfs_valid_name(name))
        return NULL;
    namelen = strlen(name);
    if (namelen > VFS_NAME_MAX)
        return NULL;

    pde = kmalloc(sizeof(*pde) + namelen + 1, ALLOC_NOWAIT | ALLOC_ZERO);
    if (!pde)
        return NULL;
    pde->mode = mode;
    INIT_LIST_HEAD(&pde->sibling);
    INIT_LIST_HEAD(&pde->children);
    memcpy(pde->name, name, namelen + 1);
    return pde;
}

static struct procfs_entry *procfs_insert_entry(struct procfs_entry *parent,
                                                struct procfs_entry *pde)
{
    struct procfs_entry *cur;

    spin_lock(&procfs_lock);
    parent = parent ? parent : &procfs_root;
    if (!S_ISDIR(parent->mode) || proc_nextino >= PROC_PID_INO_BASE) {
        spin_unlock(&procfs_lock);
        kfree(pde);
        return NULL;
    }
    list_for_each_entry (cur, &parent->children, sibling) {
        if (!strcmp(cur->name, pde->name)) {
            spin_unlock(&procfs_lock);
            kfree(pde);
            return NULL;
        }
    }
    pde->ino = proc_nextino++;
    pde->parent = parent;
    list_add_tail(&pde->sibling, &parent->children);
    spin_unlock(&procfs_lock);
    return pde;
}

struct procfs_entry *procfs_create(const char *name, umode_t mode,
                                   struct procfs_entry *parent,
                                   proc_show_fn show, void *data)
{
    umode_t perms = (mode & 0777) ? (mode & 0777) : 0444;
    struct procfs_entry *pde;

    if (!show)
        return NULL;
    pde = procfs_alloc_entry(name, S_IFREG | perms);
    if (!pde)
        return NULL;
    pde->iops = &procfs_file_iops;
    pde->fops = &procfs_file_fops;
    pde->show = show;
    pde->data = data;
    return procfs_insert_entry(parent, pde);
}

struct procfs_entry *procfs_symlink(const char *name,
                                    struct procfs_entry *parent,
                                    const struct inode_operations *iops,
                                    void *data)
{
    struct procfs_entry *pde;

    if (!iops)
        return NULL;
    pde = procfs_alloc_entry(name, S_IFLNK | 0777);
    if (!pde)
        return NULL;
    pde->iops = iops;
    pde->data = data;
    return procfs_insert_entry(parent, pde);
}

static struct dentry *procfs_lookup(struct inode *dir, struct dentry *dentry)
{
    struct procfs_entry *parent = proc_i(dir)->pde;
    struct procfs_entry *found = NULL;
    struct procfs_entry *cur;

    spin_lock(&procfs_lock);
    list_for_each_entry (cur, &parent->children, sibling) {
        if (!strcmp(cur->name, dentry->d_name)) {
            found = cur;
            break;
        }
    }
    spin_unlock(&procfs_lock);

    if (found) {
        struct inode *inode = i_alloc(dir->i_sb);

        if (!inode)
            return ERR_PTR(-ENOMEM);
        inode->i_ino = found->ino;
        inode->i_mode = found->mode;
        inode->i_nlink = S_ISDIR(found->mode) ? 2 : 1;
        inode->i_ops = found->iops;
        inode->i_fops = found->fops;
        proc_i(inode)->pde = found;
        dentry->d_inode = inode;
        return dentry;
    }

    if (parent == &procfs_root)
        return procfs_pid_lookup(dir, dentry);
    return ERR_PTR(-ENOENT);
}

static int proc_readdir(struct file *file, struct dirctx *ctx)
{
    struct inode *dir = file->f_inode;
    struct procfs_entry *parent = proc_i(dir)->pde;
    uint64_t parent_ino = parent->parent ? parent->parent->ino : PROC_ROOT_INO;

    if (ctx->pos == 0) {
        if (!dir_emit(ctx, ".", 1, 1, dir->i_ino, DT_DIR))
            return 0;
        ++ctx->pos;
    }
    if (ctx->pos == 1) {
        if (!dir_emit(ctx, "..", 2, 2, parent_ino, DT_DIR))
            return 0;
        ++ctx->pos;
    }

    while ((uint64_t)ctx->pos < PROC_PID_INO_BASE) {
        struct procfs_entry *found = NULL;
        struct procfs_entry *cur;
        bool ok;

        spin_lock(&procfs_lock);
        list_for_each_entry (cur, &parent->children, sibling) {
            if (cur->ino >= (uint64_t)ctx->pos) {
                found = cur;
                break;
            }
        }
        spin_unlock(&procfs_lock);

        if (!found) {
            if (parent == &procfs_root)
                ctx->pos = (loff_t)PROC_PID_INO_BASE;
            break;
        }
        ok = dir_emit(ctx, found->name, strlen(found->name),
                      (loff_t)(found->ino + 1), found->ino,
                      proc_mode_dtype(found->mode));
        if (!ok)
            return 0;
        ctx->pos = (loff_t)(found->ino + 1);
    }

    if (parent == &procfs_root)
        procfs_emit_pids(ctx, (loff_t)PROC_PID_INO_BASE);
    return 0;
}

static const struct file_operations procfs_dir_fops = {
    .llseek = generic_llseek,
    .readdir = proc_readdir,
};

static const struct inode_operations procfs_dir_iops = {
    .lookup = procfs_lookup,
    .getattr = simple_getattr,
};

static struct inode *proc_alloc_inode(struct super_block *sb)
{
    struct proc_inode *pi = kmalloc(sizeof(*pi), ALLOC_WAIT | ALLOC_ZERO);

    (void)sb;
    if (!pi)
        return NULL;
    return &pi->vfs_inode;
}

static void proc_destroy_inode(struct inode *inode)
{
    struct proc_inode *pi = proc_i(inode);

    pid_put(pi->pid);
    kfree(pi);
}

static const struct super_operations proc_sops = {
    .alloc_inode = proc_alloc_inode,
    .destroy_inode = proc_destroy_inode,
    .statfs = simple_statfs,
};

static int procfs_sb_open(struct super_block *sb, unsigned int flags)
{
    struct inode *dir __free(iput) = NULL;
    struct dentry *root;

    (void)flags;
    sb->s_magic = PROC_SUPER_MAGIC;
    sb->s_ops = &proc_sops;
    sb->s_flags |= SB_RDONLY;
    dir = i_alloc(sb);
    if (!dir)
        return -ENOMEM;
    root = d_alloc(NULL, "/", 1);
    if (IS_ERR(root))
        return PTR_ERR(root);

    dir->i_ino = PROC_ROOT_INO;
    dir->i_mode = S_IFDIR | 0555;
    dir->i_nlink = 2;
    dir->i_ops = &procfs_dir_iops;
    dir->i_fops = &procfs_dir_fops;
    proc_i(dir)->pde = &procfs_root;
    root->d_inode = move(dir);
    sb->s_root = root;
    return 0;
}

static void procfs_sb_close(struct super_block *sb)
{
    (void)sb;
}

static struct file_system_type proc_type = {
    .name = "proc",
    .nodev = true,
    .open = procfs_sb_open,
    .close = procfs_sb_close,
};

MODULE_FILESYSTEM_INIT(proc, 80);
