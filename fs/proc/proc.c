#include <nuvix/alloc.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/list.h>
#include <nuvix/macro.h>
#include <nuvix/module.h>
#include <nuvix/pid.h>
#include <nuvix/printk.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>
#include "proc.h"

#define PROCFS_SUPER_MAGIC 0x9fa0

extern const struct procfs_spec __procfs_entries_start[],
    __procfs_entries_end[];

struct procfs_entry {
    uint64_t ino;
    umode_t mode;
    struct procfs_entry *parent;
    struct list_head sibling;
    struct list_head children;
    const struct inode_operations *iops;
    const struct file_operations *fops;
    const struct procfs_spec *spec;
    char name[];
};

static const struct inode_operations procfs_dir_iops;
static const struct file_operations procfs_dir_fops;
static const struct file_operations procfs_file_fops;

const struct inode_operations procfs_file_iops = {
    .getattr = simple_getattr,
};

static uint64_t procfs_nextino = PROCFS_FIRST_INO;

static struct procfs_entry procfs_root = {
    .ino = PROCFS_ROOT_INO,
    .mode = S_IFDIR | 0555,
    .children = LIST_INIT_HEAD(procfs_root.children),
    .iops = &procfs_dir_iops,
    .fops = &procfs_dir_fops,
};

static int procfs_file_open(struct file *file)
{
    struct procfs_entry *pde = procfs_i(file->f_inode)->pde;

    return procfs_generic_open(file, pde->spec->show, pde->spec->data);
}

static const struct file_operations procfs_file_fops = {
    .open = procfs_file_open,
    .llseek = generic_llseek,
    .read = procfs_generic_read,
    .release = procfs_generic_release,
};

static struct procfs_entry *procfs_entry_find(struct procfs_entry *parent,
                                              const char *name)
{
    struct procfs_entry *entry;

    list_for_each_entry (entry, &parent->children, sibling) {
        if (!strcmp(entry->name, name))
            return entry;
    }
    return NULL;
}

static struct procfs_entry *procfs_entry_add(struct procfs_entry *parent,
                                             const char *name, size_t len,
                                             const struct procfs_spec *spec)
{
    struct procfs_entry *entry;

    if (procfs_nextino >= PROCFS_PID_INO_BASE)
        return ERR_PTR(-EOVERFLOW);
    entry = kmalloc(sizeof(*entry) + len + 1, ALLOC_WAIT | ALLOC_ZERO);
    if (!entry)
        return ERR_PTR(-ENOMEM);

    entry->ino = procfs_nextino++;
    entry->parent = parent;
    entry->spec = spec;
    entry->mode = spec ? spec->mode : S_IFDIR | 0555;
    memcpy(entry->name, name, len + 1);
    INIT_LIST_HEAD(&entry->children);
    if (!spec) {
        entry->iops = &procfs_dir_iops;
        entry->fops = &procfs_dir_fops;
    } else if (S_ISLNK(spec->mode)) {
        entry->iops = spec->iops;
    } else {
        entry->iops = &procfs_file_iops;
        entry->fops = &procfs_file_fops;
    }
    list_add_tail(&entry->sibling, &parent->children);
    return entry;
}

static int procfs_entry_register(const struct procfs_spec *spec)
{
    struct procfs_entry *parent = &procfs_root;
    const char *path = spec->path;
    char name[VFS_NAME_MAX + 1];

    if (strlen(path) >= PATH_MAX)
        return -ENAMETOOLONG;
    for (;;) {
        const char *slash = strchr(path, '/');
        size_t len = slash ? (size_t)(slash - path) : strlen(path);
        struct procfs_entry *entry;

        if (!len)
            return -EINVAL;
        if (len > VFS_NAME_MAX)
            return -ENAMETOOLONG;
        memcpy(name, path, len);
        name[len] = '\0';
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            return -EINVAL;
        if (parent == &procfs_root && procfs_parse_pid(name))
            return -EINVAL;

        entry = procfs_entry_find(parent, name);
        if (!entry) {
            entry = procfs_entry_add(parent, name, len, slash ? NULL : spec);
            if (IS_ERR(entry))
                return PTR_ERR(entry);
        } else if (!slash) {
            return -EEXIST;
        }
        if (!slash)
            return 0;
        if (!S_ISDIR(entry->mode))
            return -ENOTDIR;
        parent = entry;
        path = slash + 1;
    }
}

static struct dentry *procfs_dir_lookup(struct inode *dir,
                                        struct dentry *dentry)
{
    struct procfs_entry *parent = procfs_i(dir)->pde;
    struct procfs_entry *found = procfs_entry_find(parent, dentry->d_name);

    if (found) {
        struct inode *inode = i_alloc(dir->i_sb);

        if (!inode)
            return ERR_PTR(-ENOMEM);
        inode->i_ino = found->ino;
        inode->i_mode = found->mode;
        inode->i_nlink = S_ISDIR(found->mode) ? 2 : 1;
        inode->i_ops = found->iops;
        inode->i_fops = found->fops;
        procfs_i(inode)->pde = found;
        dentry->d_inode = inode;
        return dentry;
    }

    if (parent == &procfs_root)
        return procfs_pid_lookup(dir, dentry);
    return ERR_PTR(-ENOENT);
}

static int procfs_dir_readdir(struct file *file, struct dirctx *ctx)
{
    struct inode *dir = file->f_inode;
    struct procfs_entry *parent = procfs_i(dir)->pde;
    struct procfs_entry *entry;
    uint64_t parent_ino =
        parent->parent ? parent->parent->ino : PROCFS_ROOT_INO;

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

    list_for_each_entry (entry, &parent->children, sibling) {
        if (entry->ino < (uint64_t)ctx->pos)
            continue;
        if (!dir_emit(ctx, entry->name, strlen(entry->name),
                      (loff_t)(entry->ino + 1), entry->ino,
                      procfs_mode_dtype(entry->mode)))
            return 0;
        ctx->pos = (loff_t)entry->ino + 1;
    }

    if (parent == &procfs_root) {
        if ((uint64_t)ctx->pos < PROCFS_PID_INO_BASE)
            ctx->pos = (loff_t)PROCFS_PID_INO_BASE;
        procfs_emit_pids(ctx, (loff_t)PROCFS_PID_INO_BASE);
    }
    return 0;
}

static const struct file_operations procfs_dir_fops = {
    .llseek = generic_llseek,
    .readdir = procfs_dir_readdir,
};

static const struct inode_operations procfs_dir_iops = {
    .lookup = procfs_dir_lookup,
    .getattr = simple_getattr,
};

static struct inode *procfs_alloc_inode(struct super_block *sb)
{
    struct procfs_inode *pi = kmalloc(sizeof(*pi), ALLOC_WAIT | ALLOC_ZERO);

    (void)sb;
    if (!pi)
        return NULL;
    return &pi->vfs_inode;
}

static void procfs_destroy_inode(struct inode *inode)
{
    struct procfs_inode *pi = procfs_i(inode);

    pid_put(pi->pid);
    kfree(pi);
}

static const struct super_operations procfs_sops = {
    .alloc_inode = procfs_alloc_inode,
    .destroy_inode = procfs_destroy_inode,
    .statfs = simple_statfs,
};

static int procfs_open(struct super_block *sb, unsigned int flags)
{
    struct inode *dir __free(iput) = NULL;
    struct dentry *root;

    (void)flags;
    sb->s_magic = PROCFS_SUPER_MAGIC;
    sb->s_ops = &procfs_sops;
    sb->s_flags |= SB_RDONLY;
    dir = i_alloc(sb);
    if (!dir)
        return -ENOMEM;
    root = d_alloc(NULL, "/", 1);
    if (IS_ERR(root))
        return PTR_ERR(root);

    dir->i_ino = PROCFS_ROOT_INO;
    dir->i_mode = S_IFDIR | 0555;
    dir->i_nlink = 2;
    dir->i_ops = &procfs_dir_iops;
    dir->i_fops = &procfs_dir_fops;
    procfs_i(dir)->pde = &procfs_root;
    root->d_inode = move(dir);
    sb->s_root = root;
    return 0;
}

static void procfs_close(struct super_block *sb)
{
    (void)sb;
}

static int procfs_init(void)
{
    for (const struct procfs_spec *spec = __procfs_entries_start;
         spec < __procfs_entries_end; ++spec) {
        int ret = procfs_entry_register(spec);

        if (ret) {
            pr_err("procfs: failed to register %s (%d)\n", spec->path, ret);
            return ret;
        }
    }
    return 0;
}

static struct file_system_type proc_type = {
    .name = "proc",
    .nodev = true,
    .init = procfs_init,
    .open = procfs_open,
    .close = procfs_close,
};

MODULE_FILESYSTEM_INIT(proc);
