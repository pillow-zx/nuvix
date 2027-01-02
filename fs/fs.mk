obj-y += fs/pipe.c
obj-y += fs/vfs/fdtable.c
obj-y += fs/vfs/poll.c
obj-y += fs/vfs/file.c
obj-y += fs/vfs/kiov.c
obj-y += fs/vfs/super.c
obj-y += fs/vfs/mount.c
obj-y += fs/vfs/path.c
obj-y += fs/vfs/dentry.c
obj-y += fs/vfs/inode.c
obj-y += fs/vfs/attr.c
obj-y += fs/vfs/libfs.c

obj-$(CONFIG_EXT2_FS) += fs/ext2/file.c
obj-$(CONFIG_EXT2_FS) += fs/ext2/dir.c
obj-$(CONFIG_EXT2_FS) += fs/ext2/inode.c
obj-$(CONFIG_EXT2_FS) += fs/ext2/bmap.c
obj-$(CONFIG_EXT2_FS) += fs/ext2/super.c
obj-$(CONFIG_EXT2_FS) += fs/ext2/balloc.c
obj-$(CONFIG_EXT2_FS) += fs/ext2/ialloc.c
obj-$(CONFIG_EXT2_FS) += fs/ext2/namei.c

obj-$(CONFIG_PROC_FS) += fs/proc/proc.c
obj-$(CONFIG_PROC_FS) += fs/proc/base.c
obj-$(CONFIG_PROC_FS) += fs/proc/pid.c
obj-$(CONFIG_PROC_FS) += fs/proc/info.c
obj-$(CONFIG_PROC_FS) += fs/proc/cmdline.c
obj-$(CONFIG_PROC_FS) += fs/proc/meminfo.c
obj-$(CONFIG_PROC_FS) += fs/proc/mounts.c

obj-$(CONFIG_TMPFS) += fs/tmpfs/super.c
obj-$(CONFIG_TMPFS) += fs/tmpfs/inode.c
obj-$(CONFIG_TMPFS) += fs/tmpfs/dir.c
obj-$(CONFIG_TMPFS) += fs/tmpfs/file.c
obj-$(CONFIG_DEVTMPFS) += fs/tmpfs/devtmpfs.c

