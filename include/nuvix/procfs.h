#ifndef _NUVIX_PROCFS_H
#define _NUVIX_PROCFS_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/errno.h>
#include <nuvix/macro.h>
#include <nuvix/stat.h>

struct inode_operations;
struct procfs_buf;

typedef int (*procfs_show_fn)(struct procfs_buf *buf, void *data);

#ifdef CONFIG_PROC_FS

int procfs_printf(struct procfs_buf *buf, const char *fmt, ...) __printf(2, 3);
int procfs_puts(struct procfs_buf *buf, const char *s);
int procfs_putc(struct procfs_buf *buf, char c);

struct procfs_spec {
    const char *path;
    umode_t mode;
    union {
        procfs_show_fn show;
        const struct inode_operations *iops;
    };
    void *data;
};

#define __PROCFS_ENTRY(kind, path_, ...)                                       \
    static const struct procfs_spec CONCAT(__procfs_entry_, __COUNTER__)       \
        __used __aligned(ALIGNOF(struct procfs_spec))                          \
            __section(".procfs_entries." kind "." path_) = {.path = (path_),   \
                                                            __VA_ARGS__}

#define PROCFS_FILE_DATA(path_, perm, fn, priv)                                \
    __PROCFS_ENTRY("file", path_, .mode = S_IFREG | ((perm) & 0777),           \
                   .show = (fn), .data = (priv))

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

#define PROCFS_FILE_DATA(path_, perm, fn, priv)                                \
    struct CONCAT(__procfs_unused_, __COUNTER__)

#endif /* CONFIG_PROC_FS */

#define PROCFS_FILE(path_, perm, fn) PROCFS_FILE_DATA(path_, perm, fn, NULL)

#endif /* _NUVIX_PROCFS_H */
