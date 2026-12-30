#ifndef _NUVIX_FS_H
#define _NUVIX_FS_H

#include <nuvix/ctypes.h>
#include <nuvix/macro.h>
#include <nuvix/mutex.h>
#include <nuvix/refcount.h>
#include <nuvix/stat.h>
#include <nuvix/kiov.h>
#include <nuvix/path.h>
#include <nuvix/cleanup.h>
#include <nuvix/hlist.h>
#include <nuvix/mapping.h>
#include <nuvix/poll.h>
#include <nuvix/wait.h>

#define VFS_NAME_MAX     255

#define O_RDONLY         00000000
#define O_WRONLY         00000001
#define O_RDWR           00000002
#define O_ACCMODE        00000003
#define O_CREAT          00000100
#define O_EXCL           00000200
#define O_NOCTTY         00000400
#define O_TRUNC          00001000
#define O_APPEND         00002000
#define O_NONBLOCK       00004000
#define O_LARGEFILE      00100000
#define O_DIRECTORY      00200000
#define O_NOFOLLOW       00400000
#define O_CLOEXEC        02000000
#define O_PATH           010000000

#define SEEK_SET         0
#define SEEK_CUR         1
#define SEEK_END         2

#define RENAME_NOREPLACE (1U << 0)

#define F_DUPFD          0
#define F_GETFD          1
#define F_SETFD          2
#define F_GETFL          3
#define F_SETFL          4
#define F_DUPFD_CLOEXEC  1030
#define F_SETPIPE_SZ     1031
#define F_GETPIPE_SZ     1032

#define LOCK_SH          (1U << 0)
#define LOCK_EX          (1U << 1)
#define LOCK_NB          (1U << 2)
#define LOCK_UN          (1U << 3)

#define FIONREAD         0x541b

#define FILE_READ(file)                                                        \
    ({                                                                         \
        unsigned int __flags = READ_ONCE((file)->f_flags);                     \
        !(__flags & O_PATH) && ((__flags & O_ACCMODE) != O_WRONLY);            \
    })
#define FILE_WRITE(file)                                                       \
    ({                                                                         \
        unsigned int __flags = READ_ONCE((file)->f_flags);                     \
        !(__flags & O_PATH) && ((__flags & O_ACCMODE) != O_RDONLY);            \
    })
#define FILE_RDWR(file)                                                        \
    ((READ_ONCE((file)->f_flags) & (O_PATH | O_ACCMODE)) == O_RDWR)

struct blkdev;
struct file;
struct inode;
struct pipe;
struct dentry;
struct dirctx;
struct super_block;
struct file_system_type;
struct file_operations;
struct inode_operations;
struct super_operations;
struct vm_struct;

#define IOCB_APPEND    (1U << 0)
#define IOCB_WRITEBACK (1U << 1)

struct kiocb {
    struct file *file;
    loff_t pos;
    unsigned int flags;
};

#define kiocb_flags(file)                                                      \
    ((READ_ONCE((file)->f_flags) & O_APPEND) ? IOCB_APPEND : 0U)

#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12
#define DT_WHT     14

#define ATTR_MODE      (1U << 0)
#define ATTR_SIZE      (1U << 3)
#define ATTR_ATIME     (1U << 4)
#define ATTR_MTIME     (1U << 5)
#define ATTR_CTIME     (1U << 6)
#define ATTR_ATIME_SET (1U << 7)
#define ATTR_MTIME_SET (1U << 8)

struct iattr {
    unsigned int ia_valid;
    umode_t ia_mode;
    loff_t ia_size;
    struct timespec64 ia_atime;
    struct timespec64 ia_mtime;
    struct timespec64 ia_ctime;
};

typedef bool (*filldir_t)(struct dirctx *, const char *, int, loff_t, u64,
                          unsigned);

struct dirctx {
    filldir_t actor;
    loff_t pos;
};

static __always_inline bool dir_emit(struct dirctx *ctx, const char *name,
                                     int namelen, loff_t offset, u64 ino,
                                     unsigned type)
{
    return ctx->actor(ctx, name, namelen, offset, ino, type);
}

/* equal to linux_dirent64 */
struct dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};

static_assert(offsetof(struct dirent64, d_name) == 19,
              "invalid dirent64 layout");

struct file_operations {
    int (*open)(struct file *);
    loff_t (*llseek)(struct file *, loff_t, int);
    ssize_t (*read)(struct kiocb *, struct kiov *);
    ssize_t (*write)(struct kiocb *, struct kiov *);
    poll_t (*poll)(struct file *, struct poll_table *);
    long (*ioctl)(struct file *, unsigned int, unsigned long);
    int (*readdir)(struct file *, struct dirctx *);
    int (*fsync)(struct file *);
    int (*release)(struct file *);
    int (*mmap)(struct file *, struct vm_struct *);
    int (*fault)(struct file *, uint64_t, paddr_t *);
};

struct file_ra {
    uint64_t next;
    unsigned int window;
};

struct file {
    refcount_t f_count;
    const struct file_operations *f_ops;
    unsigned int f_flags;
    unsigned int f_pipe;
    struct mutex f_pos_lock;
    unsigned int f_flock_state;
    int64_t f_pos;
    struct file_ra f_ra;
    struct inode *f_inode;
    struct path f_path;
    void *f_private;
};

struct inode_operations {
    struct dentry *(*lookup)(struct inode *, struct dentry *);
    int (*setattr)(struct inode *, const struct iattr *);
    int (*getattr)(struct inode *, struct kstat *);
    int (*create)(struct inode *, struct dentry *, umode_t);
    int (*link)(struct dentry *, struct inode *, struct dentry *);
    int (*unlink)(struct inode *, struct dentry *);
    int (*symlink)(struct inode *, struct dentry *, const char *);
    ssize_t (*readlink)(struct inode *, char *, size_t);
    struct dentry *(*mkdir)(struct inode *, struct dentry *, umode_t);
    int (*rmdir)(struct inode *, struct dentry *);
    int (*mknod)(struct inode *, struct dentry *, umode_t, dev_t);
    int (*rename)(struct inode *, struct dentry *, struct inode *, struct dentry *, unsigned int);
};

#define I_NEW     (1U << 0)
#define I_FREEING (1U << 1)

struct inode {
    refcount_t i_count;
    unsigned int i_state;
    struct mutex i_mutex;
    struct mutex i_wlock;
    struct super_block *i_sb;
    DECLARE_WAIT_QUEUE(i_wait);
    int i_flock;
    uint64_t i_ino;
    loff_t i_size;
    uint64_t i_blocks;
    struct timespec64 i_atime;
    struct timespec64 i_mtime;
    struct timespec64 i_ctime;
    unsigned int i_nlink;
    unsigned int i_mode;
    dev_t i_rdev;
    const struct inode_operations *i_ops;
    const struct file_operations *i_fops;
    struct pipe *i_pipe;
    struct mapping i_mapping;
    struct hlist_node i_hash;
    void *i_private;
};

struct super_operations {
    struct inode *(*alloc_inode)(struct super_block *);
    void (*evict_inode)(struct inode *);
    void (*destroy_inode)(struct inode *);
    int (*statfs)(struct super_block *, struct statfs *);
};

#define SB_RDONLY (1U << 0)

struct super_block {
    struct blkdev *s_bdev;
    struct dentry *s_root;
    unsigned long s_magic;
    unsigned int s_flags;
    loff_t s_maxbytes;
    int64_t s_time_min;
    int64_t s_time_max;
    unsigned int s_time_gran;
    const struct super_operations *s_ops;
    const struct file_system_type *s_type;
    void *s_private;
};

static inline bool sb_readonly(const struct super_block *sb)
{
    return sb->s_flags & SB_RDONLY;
}

struct dentry_operations {
    bool (*d_revalidate)(struct dentry *);
};

struct dentry {
    refcount_t d_count;
    struct dentry *d_parent;
    struct inode *d_inode;
    const struct dentry_operations *d_ops;
    char *d_name;
    unsigned int d_nlen;
    struct hlist_node d_hash;
};

static inline bool d_is_root(const struct dentry *dentry)
{
    return dentry == dentry->d_parent;
}

extern const struct file_operations fifo_file_operations;

long pipe_fcntl(struct file *file, unsigned int cmd, unsigned long arg);

int simple_statfs(struct super_block *sb, struct statfs *buf);
int simple_getattr(struct inode *inode, struct kstat *stat);
loff_t generic_llseek(struct file *file, loff_t off, int whence);
ssize_t generic_file_read(struct kiocb *iocb, struct kiov *iov);
ssize_t generic_file_write(struct kiocb *iocb, struct kiov *iov);
int noop_fsync(struct file *file);

struct file *fget(struct file *file);

int fput(struct file *file);

DECLARE_FREE(fput, struct file *, if (_T) fput(_T));

unsigned int file_readahead(const struct file *file, uint64_t idx,
                            unsigned int nr, loff_t size);

void file_readahead_update(struct file *file, uint64_t idx, unsigned int nr,
                           unsigned int ahead, bool issued);

bool inode_update(struct inode *inode, unsigned int flags);
void inode_apply_attr(struct inode *inode, const struct iattr *attr);

struct inode *i_alloc(struct super_block *sb);

void ihold(struct inode *inode);

void iput(struct inode *inode);

DECLARE_FREE(iput, struct inode *, if (_T) iput(_T));

struct inode *icache_find(struct super_block *sb, uint64_t ino);

struct inode *icache_insert(struct inode *inode);

int icache_inserts(struct inode *inode);

void icache_ready(struct inode *inode);

void icache_abort(struct inode *inode);

struct dentry *d_alloc(struct dentry *parent, const char *name, size_t len);

void dget(struct dentry *dentry);

void dput(struct dentry *dentry);

struct dentry *dget_parent(struct dentry *dentry);

void d_move(struct dentry *dentry, struct dentry *target, char *new_name);

char *dentry_path(const struct path *path, char *buffer, size_t size);

struct dentry *dcache_find(struct dentry *parent, const char *name,
                           unsigned int len);

struct dentry *dcache_insert(struct dentry *dentry);

void dcache_drop(struct dentry *dentry);

#endif /* ifndef _NUVIX_FS_H */
