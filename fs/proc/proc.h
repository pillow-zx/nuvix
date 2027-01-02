#ifndef _NUVIX_FS_PROC_H
#define _NUVIX_FS_PROC_H

#include <nuvix/fs.h>
#include <nuvix/procfs.h>

#define PROCFS_U64_DIGITS   20
#define PROCFS_ROOT_INO     1ULL
#define PROCFS_FIRST_INO    2ULL
#define PROCFS_PID_INO_BASE (1ULL << 32)

#define PROCFS_LINK(path_, ops)                                                \
    __PROCFS_ENTRY("link", path_, .mode = S_IFLNK | 0777, .iops = (ops))

struct pid;
struct task;
struct procfs_entry;
struct procfs_pid_entry;

struct procfs_inode {
    struct inode vfs_inode;
    struct procfs_entry *pde;
    struct pid *pid;
    const struct procfs_pid_entry *pid_entry;
};

static inline struct procfs_inode *procfs_i(struct inode *inode)
{
    return container_of(inode, struct procfs_inode, vfs_inode);
}

static inline uint64_t procfs_pid_ino(int nr, uint16_t sub)
{
    return PROCFS_PID_INO_BASE | ((uint64_t)(uint32_t)nr << 16) | sub;
}

static inline unsigned int procfs_mode_dtype(umode_t mode)
{
    if (S_ISDIR(mode))
        return DT_DIR;
    if (S_ISLNK(mode))
        return DT_LNK;
    return DT_REG;
}

extern const struct inode_operations procfs_file_iops;

pid_t procfs_parse_pid(const char *name);
struct dentry *procfs_pid_lookup(struct inode *dir, struct dentry *dentry);
void procfs_emit_pids(struct dirctx *ctx, loff_t base);

int procfs_pid_status(struct procfs_buf *buf, struct task *task);
int procfs_pid_comm(struct procfs_buf *buf, struct task *task);
int procfs_pid_limits(struct procfs_buf *buf, struct task *task);

int procfs_generic_open(struct file *file, procfs_show_fn show, void *data);
ssize_t procfs_generic_read(struct kiocb *iocb, struct kiov *iov);
int procfs_generic_release(struct file *file);

#endif /* _NUVIX_FS_PROC_H */
