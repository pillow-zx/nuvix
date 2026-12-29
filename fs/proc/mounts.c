#include <nuvix/alloc.h>
#include <nuvix/blkdev.h>
#include <nuvix/module.h>
#include <nuvix/procfs.h>
#include <nuvix/vfs.h>

static void show_mount_path(struct procfs_buf *buf, const char *path)
{
    for (; *path; path++) {
        switch (*path) {
        case ' ':
            procfs_puts(buf, "\\040");
            break;
        case '\t':
            procfs_puts(buf, "\\011");
            break;
        case '\n':
            procfs_puts(buf, "\\012");
            break;
        case '\\':
            procfs_puts(buf, "\\134");
            break;
        default:
            procfs_putc(buf, *path);
        }
    }
}

static int mounts_show(struct procfs_buf *buf, void *data)
{
    char *buffer __free(kfree) = kmalloc(PATH_MAX, ALLOC_WAIT);
    struct mount *mnt;
    int ret = 0;

    (void)data;
    if (!buffer)
        return -ENOMEM;
    mutex_lock(&mount_mutex);
    for_each_mount (mnt) {
        struct super_block *sb = mnt->sb;
        struct path root = {.mnt = mnt, .dentry = sb->s_root};
        char *path = dentry_path(&root, buffer, PATH_MAX);
        unsigned int flags = mnt->flags;

        if (IS_ERR(path)) {
            ret = PTR_ERR(path);
            break;
        }
        if (sb->s_bdev)
            procfs_printf(buf, "/dev/%s ", sb->s_bdev->name);
        else
            procfs_printf(buf, "%s ", sb->s_type->name);
        show_mount_path(buf, path);
        procfs_printf(buf, " %s %s", sb->s_type->name,
                      flags & MS_RDONLY ? "ro" : "rw");
        if (flags & MS_NOSUID)
            procfs_puts(buf, ",nosuid");
        if (flags & MS_NODEV)
            procfs_puts(buf, ",nodev");
        if (flags & MS_NOEXEC)
            procfs_puts(buf, ",noexec");
        if (flags & MS_NOATIME)
            procfs_puts(buf, ",noatime");
        if (flags & MS_NODIRATIME)
            procfs_puts(buf, ",nodiratime");
        if (flags & MS_RELATIME)
            procfs_puts(buf, ",relatime");
        procfs_puts(buf, " 0 0\n");
    }
    mutex_unlock(&mount_mutex);
    return ret;
}

PROC_FILE_INIT(mounts, 0444, mounts_show);
