#ifndef _NUVIX_MOUNT_H
#define _NUVIX_MOUNT_H

#include <nuvix/list.h>
#include <nuvix/mutex.h>
#include <nuvix/refcount.h>

struct dentry;
struct path;
struct super_block;

#define MS_RDONLY      (1UL << 0)
#define MS_NOSUID      (1UL << 1)
#define MS_NODEV       (1UL << 2)
#define MS_NOEXEC      (1UL << 3)
#define MS_REMOUNT     (1UL << 5)
#define MS_NOATIME     (1UL << 10)
#define MS_NODIRATIME  (1UL << 11)
#define MS_SILENT      (1UL << 15)
#define MS_RELATIME    (1UL << 21)
#define MS_STRICTATIME (1UL << 24)
#define MS_MGC_VAL     0xc0ed0000UL
#define MS_MGC_MSK     0xffff0000UL

#define MS_ATIME_MASK  (MS_NOATIME | MS_NODIRATIME | MS_RELATIME)
#define MS_MOUNT_MASK                                                          \
    (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_ATIME_MASK)

struct mount {
    struct super_block *sb;
    struct mount *parent;
    struct dentry *mntpoint;
    refcount_t refs;
    struct list_head node;
    unsigned int flags;
};

extern struct mutex mount_mutex;
extern struct list_head mounts;

#define for_each_mount(mnt) list_for_each_entry (mnt, &mounts, node)

static inline unsigned int mnt_flags(const struct mount *mnt)
{
    return load_relaxed(&mnt->flags);
}

static inline bool mnt_readonly(const struct mount *mnt)
{
    return mnt_flags(mnt) & MS_RDONLY;
}

int vfs_mount(void);
int vfs_get_root(struct path *path);
void mnt_put(struct mount *mnt);
void vfs_follow_mount(struct path *path);
bool is_mntpoint(const struct path *path);

#endif
