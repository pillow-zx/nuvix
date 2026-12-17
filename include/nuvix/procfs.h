#ifndef _NUVIX_PROCFS_H
#define _NUVIX_PROCFS_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/errno.h>
#include <nuvix/stat.h>

struct inode_operations;
struct procfs_buf;
struct procfs_entry;

typedef int (*proc_show_fn)(struct procfs_buf *buf, void *data);

#ifdef CONFIG_PROC_FS

int procfs_printf(struct procfs_buf *buf, const char *fmt, ...) __printf(2, 3);
int procfs_puts(struct procfs_buf *buf, const char *s);
int procfs_putc(struct procfs_buf *buf, char c);

struct procfs_entry *procfs_create(const char *name, umode_t mode,
                                   struct procfs_entry *parent,
                                   proc_show_fn show, void *data);

struct procfs_entry *procfs_symlink(const char *name,
                                    struct procfs_entry *parent,
                                    const struct inode_operations *iops,
                                    void *data);

#else /* !CONFIG_PROC_FS */

static inline __printf(2, 3) int procfs_printf(struct procfs_buf *buf,
                                               const char *fmt, ...)
{
    (void)buf;
    (void)fmt;
    return 0;
}

static inline int procfs_puts(struct procfs_buf *buf, const char *s)
{
    (void)buf;
    (void)s;
    return 0;
}

static inline int procfs_putc(struct procfs_buf *buf, char c)
{
    (void)buf;
    (void)c;
    return 0;
}

static inline struct procfs_entry *procfs_create(const char *name, umode_t mode,
                                                 struct procfs_entry *parent,
                                                 proc_show_fn show, void *data)
{
    (void)name;
    (void)mode;
    (void)parent;
    (void)show;
    (void)data;
    return NULL;
}

static inline struct procfs_entry *
procfs_symlink(const char *name, struct procfs_entry *parent,
               const struct inode_operations *iops, void *data)
{
    (void)name;
    (void)parent;
    (void)iops;
    (void)data;
    return NULL;
}

#endif /* CONFIG_PROC_FS */

#endif /* _NUVIX_PROCFS_H */
