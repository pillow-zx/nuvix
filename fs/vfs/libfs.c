#include <nuvix/fs.h>
#include <nuvix/layout.h>

int simple_statfs(struct super_block *sb, struct statfs *buf)
{
    buf->f_type = sb->s_magic;
    buf->f_bsize = PAGE_SIZE;
    buf->f_namelen = VFS_NAME_MAX;
    buf->f_frsize = PAGE_SIZE;
    return 0;
}
