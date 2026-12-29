#include <nuvix/blkdev.h>
#include <nuvix/errno.h>
#include <nuvix/fs.h>
#include <nuvix/module.h>
#include <nuvix/page.h>
#include <nuvix/alloc.h>
#include <nuvix/vfs.h>

#include "ext2.h"

struct cache_page *ext2_get_block(struct super_block *sb, uint64_t blk)
{
    struct cache_page *cp;

    if (blk >= ext2_sb_info(sb)->s_es->s_blocks_count)
        return ERR_PTR(-EIO);
    mapping_get(&sb->s_bdev->mapping, blk, 1, &cp);
    return cp;
}

struct cache_page *ext2_get_grp_desc(struct super_block *sb, uint32_t grp,
                                     uint32_t *off)
{
    struct ext2_sb_info *sbi = ext2_sb_info(sb);
    uint32_t nr = sbi->block_size / sizeof(struct ext2_group_desc);
    uint64_t blk = (uint64_t)sbi->s_es->s_first_data_block + 1 + grp / nr;

    *off = (grp % nr) * sizeof(struct ext2_group_desc);
    return ext2_get_block(sb, blk);
}

static int ext2_check_super(struct ext2_sb_info *sbi)
{
    struct ext2_super_block *es = sbi->s_es;
    uint32_t bsize;
    uint32_t isize;

    if (es->s_magic != EXT2_SUPER_MAGIC)
        return -ENODATA;
    if ((es->s_feature_incompat & ~EXT2_FEATURE_INCOMPAT_FILETYPE) ||
        (es->s_feature_compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) ||
        es->s_log_block_size != 2)
        return -EOPNOTSUPP;

    bsize = 1024U << es->s_log_block_size;
    isize = es->s_rev_level == 0 ? EXT2_GOOD_OLD_INODE_SIZE : es->s_inode_size;
    if (isize < EXT2_GOOD_OLD_INODE_SIZE || isize > bsize || bsize % isize)
        return -EINVAL;
    if (!es->s_blocks_count || !es->s_inodes_count || !es->s_blocks_per_group ||
        !es->s_inodes_per_group || es->s_first_data_block >= es->s_blocks_count ||
        es->s_blocks_per_group > bsize * 8)
        return -EINVAL;

    sbi->block_size = bsize;
    sbi->inode_size = isize;
    return 0;
}

static struct dentry *ext2_get_root(struct super_block *sb)
{
    struct inode *inode;
    struct dentry *root;

    inode = ext2_iget(sb, EXT2_ROOT_INO);
    if (IS_ERR(inode))
        return ERR_PTR(PTR_ERR(inode));
    if (!S_ISDIR(inode->i_mode)) {
        iput(inode);
        return ERR_PTR(-EINVAL);
    }

    root = d_alloc(NULL, "/", 1);
    if (IS_ERR(root)) {
        iput(inode);
        return root;
    }

    root->d_inode = inode;
    return root;
}

static int ext2_open(struct super_block *sb, unsigned int flags)
{
    struct ext2_super_block *es;
    struct ext2_sb_info *sbi __free(kfree) =
        kmalloc(sizeof(*sbi), ALLOC_WAIT | ALLOC_ZERO);
    struct dentry *root;
    int ret;

    if (!sbi)
        return -ENOMEM;
    mutex_init(&sbi->mutex);
    mapping_get(&sb->s_bdev->mapping, 0, 1, &sbi->s_sbh);
    if (IS_ERR(sbi->s_sbh))
        return PTR_ERR(sbi->s_sbh);
    mutex_lock(&sbi->s_sbh->mutex);
    es = (struct ext2_super_block *)((char *)mapping_data(sbi->s_sbh) +
                                     EXT2_SUPER_OFFSET);
    sbi->s_es = es;
    mutex_unlock(&sbi->s_sbh->mutex);
    ret = ext2_check_super(sbi);
    if (ret)
        goto fail;
    if (sbi->s_es->s_blocks_count >
        sb->s_bdev->sectors / (PAGE_SIZE / BLK_SECTOR_SIZE)) {
        ret = -EINVAL;
        goto fail;
    }
    if (sbi->s_es->s_feature_ro_compat & ~(EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER |
                                           EXT2_FEATURE_RO_COMPAT_LARGE_FILE)) {
        if (!(flags & MS_RDONLY)) {
            ret = -EOPNOTSUPP;
            goto fail;
        }
        sb->s_flags |= SB_RDONLY;
    }
    sb->s_magic = EXT2_SUPER_MAGIC;
    sb->s_maxbytes = UINT32_MAX;
    sb->s_time_min = -INT32_MAX - 1;
    sb->s_time_max = INT32_MAX;
    sb->s_time_gran = NSEC_PER_SEC;
    sb->s_private = sbi;
    sb->s_ops = &ext2_super_operations;

    root = ext2_get_root(sb);
    if (IS_ERR(root)) {
        ret = PTR_ERR(root);
        goto fail;
    }
    sb->s_root = root;
    keep(sbi);
    return 0;

fail:
    mapping_put(sbi->s_sbh);
    return ret;
}

static void ext2_close(struct super_block *sb)
{
    struct ext2_sb_info *sbi = ext2_sb_info(sb);

    mapping_put(sbi->s_sbh);
    kfree(sbi);
}

static struct file_system_type ext2_type = {
    .name = "ext2",
    .open = ext2_open,
    .close = ext2_close,
};

MODULE_FILESYSTEM_INIT(ext2, 80);
