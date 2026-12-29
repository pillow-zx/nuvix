#ifndef _NUVIX_FS_TMPFS_H
#define _NUVIX_FS_TMPFS_H

#include <nuvix/compiler.h>
#include <nuvix/fs.h>
#include <nuvix/list.h>
#include <nuvix/mutex.h>

#define TMPFS_MAGIC 0x01021994

struct tmpfs_sb {
    struct mutex mutex;
    uint64_t next_ino;
    uint64_t max_blocks;
    uint64_t used_blocks;
    uint64_t max_inodes;
    uint64_t used_inodes;
};

struct tmpfs_dirent {
    struct list_head list;
    struct inode *inode;
    unsigned int namelen;
    char name[];
};

struct tmpfs_inode {
    struct inode vfs_inode;
    union {
        struct {
            struct list_head entries;
            struct inode *parent;
        } dir;
        char *target;
    };
};

static __always_inline struct tmpfs_sb *tmpfs_sb(struct super_block *sb)
{
    return sb->s_private;
}

static __always_inline struct tmpfs_inode *tmpfs_i(struct inode *inode)
{
    return container_of(inode, struct tmpfs_inode, vfs_inode);
}

extern const struct super_operations tmpfs_super_operations;
extern const struct inode_operations tmpfs_dir_inode_operations;
extern const struct inode_operations tmpfs_file_inode_operations;
extern const struct inode_operations tmpfs_symlink_inode_operations;
extern const struct file_operations tmpfs_dir_operations;
extern const struct file_operations tmpfs_file_operations;
extern const struct mapping_operations tmpfs_mapping_operations;

int tmpfs_super_init(struct super_block *sb, umode_t mode);
void tmpfs_close(struct super_block *sb);
struct inode *tmpfs_new_inode(struct super_block *sb, umode_t mode, dev_t dev);
int tmpfs_setattr(struct inode *inode, const struct iattr *attr);

int tmpfs_charge_blocks(struct tmpfs_sb *tsb, uint64_t nr);
void tmpfs_uncharge_blocks(struct tmpfs_sb *tsb, uint64_t nr);
void tmpfs_free_dir_entries(struct inode *dir);

#endif /* ifndef _NUVIX_FS_TMPFS_H */
