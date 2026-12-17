#ifndef _NUVIX_FS_PROC_H
#define _NUVIX_FS_PROC_H

#include <nuvix/fs.h>
#include <nuvix/procfs.h>

#define PROC_U64_DIGITS   20
#define PROC_ROOT_INO     1ULL
#define PROC_FIRST_INO    2ULL
#define PROC_PID_INO_BASE (1ULL << 32)

struct pid;
struct procfs_pid_entry;

struct proc_inode {
    struct inode vfs_inode;
    struct procfs_entry *pde;
    struct pid *pid;
    const struct procfs_pid_entry *pid_entry;
};

static inline struct proc_inode *proc_i(struct inode *inode)
{
    return container_of(inode, struct proc_inode, vfs_inode);
}

static inline uint64_t proc_pid_ino(int nr, uint16_t sub)
{
    return PROC_PID_INO_BASE | ((uint64_t)(uint32_t)nr << 16) | sub;
}

static inline unsigned int proc_mode_dtype(umode_t mode)
{
    if (S_ISDIR(mode))
        return DT_DIR;
    if (S_ISLNK(mode))
        return DT_LNK;
    return DT_REG;
}

extern const struct inode_operations procfs_file_iops;

struct dentry *procfs_pid_lookup(struct inode *dir, struct dentry *dentry);
void procfs_emit_pids(struct dirctx *ctx, loff_t base);

int procfs_open(struct file *file, proc_show_fn show, void *data);
ssize_t procfs_read(struct kiocb *iocb, struct kiov *iov);
int procfs_release(struct file *file);

#endif /* _NUVIX_FS_PROC_H */
