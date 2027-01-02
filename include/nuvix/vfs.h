#ifndef _NUVIX_VFS_H
#define _NUVIX_VFS_H

#include <nuvix/fs.h>
#include <nuvix/mount.h>
#include <nuvix/cleanup.h>

#define PATH_MAX            4096
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_NO_AUTOMOUNT     0x800
#define AT_EMPTY_PATH       0x1000

#define UIO_MAXIOV          64

struct file_system_type {
    const char *name;
    bool nodev;
    int (*init)(void);
    int (*open)(struct super_block *sb, unsigned int flags);
    void (*close)(struct super_block *sb);
    struct list_head node;
};

// clang-format off
int vfs_register(struct file_system_type *type);

const struct file_system_type *vfs_find_type(const char *name);

struct super_block *vfs_open_super(struct blkdev *dev, const struct file_system_type *type, unsigned int flags);
void vfs_close_super(struct super_block *sb, unsigned int flags);

char *get_pathname(const char *upath);

int vfs_setattr(const struct path *path, struct iattr *attr);
void vfs_update(const struct path *path);

struct file *vfs_open(int dirfd, const char *path, unsigned long flags, umode_t mode);
struct file *vfs_open_exec(const char *path);
int vfs_mknod(int dirfd, const char *path, umode_t mode, dev_t dev, struct path *out);

ssize_t vfs_read(struct kiocb *, struct kiov *);

ssize_t vfs_write(struct kiocb *, struct kiov *);
//clang-format on

#endif /* ifndef _NUVIX_VFS_H */
