#include <nuvix/anon.h>
#include <nuvix/mm.h>
#include <nuvix/mapping.h>
#include <nuvix/math.h>
#include <nuvix/layout.h>
#include <nuvix/errno.h>
#include <nuvix/alloc.h>
#include <nuvix/syscall.h>
#include <nuvix/task.h>
#include <nuvix/vfs.h>
#include <nuvix/fdtable.h>
#include <asm/trap.h>

static unsigned long vm_prot(unsigned long prot)
{
    unsigned long flags = 0;

    if (prot & PROT_READ)
        flags |= VM_READ;
    if (prot & PROT_WRITE)
        flags |= VM_READ | VM_WRITE;
    if (prot & PROT_EXEC)
        flags |= VM_EXEC;
    return flags;
}

static bool range_allowed(vaddr_t start, vaddr_t end)
{
    if (start < UVADDR_START || end > USTACK_TOP)
        return false;
    return end <= USTACK_BOTTOM - PAGE_SIZE || start >= USTACK_BOTTOM;
}

static int range_end(vaddr_t start, size_t len, vaddr_t *end)
{
    if (start & (PAGE_SIZE - 1))
        return -EINVAL;
    if (!len)
        return -EINVAL;
    if (len > SIZE_MAX - (PAGE_SIZE - 1))
        return -ENOMEM;
    len = ALIGN_UP(len, PAGE_SIZE);
    if (start >= UVADDR_END || len > UVADDR_END - start)
        return -ENOMEM;
    *end = start + len;
    if (!range_allowed(start, *end))
        return -EINVAL;
    return 0;
}

static vaddr_t find_unmapped(struct mm_struct *mm, vaddr_t hint, size_t len)
{
    vaddr_t top = USTACK_BOTTOM - PAGE_SIZE;
    struct rb_node *node;

    hint = ALIGN_DOWN(hint, PAGE_SIZE);
    if (hint < UVADDR_END && len <= UVADDR_END - hint &&
        range_allowed(hint, hint + len) &&
        !vma_find_intersection(mm, RANGE_INIT(hint, hint + len)))
        return hint;

    for (node = rb_last(&mm->vma_tree); node; node = rb_prev(node)) {
        struct vm_struct *vma = rb_entry(node, struct vm_struct, node);

        if (vma->start >= top)
            continue;
        if (vma->end <= top && len <= top - vma->end)
            return top - len;
        top = vma->start;
    }
    return len <= top - UVADDR_START ? top - len : 0;
}

DEFINE_SYSCALL(mmap, vaddr_t, addr, size_t, len, unsigned long, prot,
               unsigned long, flags, int, fd, unsigned long, offset)
{
    struct mm_struct *mm = current->mm;
    struct file *file __free(fput) = NULL;
    struct vm_struct *vma __free(vma) = NULL;
    vaddr_t end;
    long ret;

    if (!len || (offset & (PAGE_SIZE - 1)) || (prot & ~PROT_ALL))
        return -EINVAL;
    if (!!(flags & MAP_SHARED) == !!(flags & MAP_PRIVATE))
        return -EINVAL;
    if (len > UVADDR_SIZE)
        return -ENOMEM;
    len = ALIGN_UP(len, PAGE_SIZE);

    if (!(flags & MAP_ANONYMOUS)) {
        if (offset > INT64_MAX || len > INT64_MAX - offset)
            return -EINVAL;
        file = fd_open(current->fdtable, fd);
        if (!file)
            return -EBADF;
        if (!S_ISREG(file->f_inode->i_mode) && !file->f_ops->mmap)
            return -ENODEV;
        if (file->f_ops->mmap && !file->f_ops->fault)
            return -ENODEV;
        if ((prot & PROT_EXEC) && file->f_path.mnt &&
            (mnt_flags(file->f_path.mnt) & MS_NOEXEC))
            return -EPERM;
        if (!FILE_READ(file))
            return -EACCES;
        if ((flags & MAP_SHARED) && !file->f_ops->mmap &&
            !file->f_inode->i_mapping.m_ops)
            return -EINVAL;
        if ((flags & MAP_SHARED) && (prot & PROT_WRITE) && !FILE_WRITE(file))
            return -EACCES;
    }

    vma = vma_alloc();
    if (!vma)
        return -ENOMEM;
    if ((flags & MAP_SHARED) && (flags & MAP_ANONYMOUS)) {
        vma->shanon = amapping_alloc();
        if (!vma->shanon)
            return -ENOMEM;
    }
    mutex_lock(&mm->mmap_lock);
    if (flags & MAP_FIXED) {
        ret = range_end(addr, len, &end);
        if (ret)
            goto out;
        ret = vma_unmap(mm, RANGE_INIT(addr, end));
        if (ret)
            goto out;
    } else {
        addr = find_unmapped(mm, addr, len);
        if (!addr) {
            ret = -ENOMEM;
            goto out;
        }
        end = addr + len;
    }
    vma->start = addr;
    vma->end = end;
    vma->flags = vm_prot(prot);
    if (flags & MAP_SHARED)
        vma->flags |= VM_SHARED;
    if (file) {
        vma->file = move(file);
        vma->offset = offset;
    }
    ret = vma_insert(mm, vma);
    Assert(!ret, "selected mmap range must be free\n");
    vma_link(vma);
    if (vma->file && vma->file->f_ops->mmap) {
        ret = vma->file->f_ops->mmap(vma->file, vma);
        if (ret) {
            vma_remove(vma);
            goto out;
        }
    }
    if (vma->file && vma->file->f_path.dentry &&
        S_ISREG(vma->file->f_inode->i_mode))
        vfs_update(&vma->file->f_path);
    keep(vma);
    ret = addr;
out:
    mutex_unlock(&mm->mmap_lock);
    return ret;
}

DEFINE_SYSCALL(mremap, vaddr_t, addr, size_t, olen, size_t, nlen, unsigned long,
               flags)
{
    struct mm_struct *mm = current->mm;
    struct vm_struct *vma;
    vaddr_t oend, naddr;
    long ret;

    if (flags & ~MREMAP_MAYMOVE)
        return -EINVAL;
    ret = range_end(addr, olen, &oend);
    if (ret)
        return ret;
    if (!nlen)
        return -EINVAL;
    if (nlen > UVADDR_SIZE)
        return -ENOMEM;
    olen = oend - addr;
    nlen = ALIGN_UP(nlen, PAGE_SIZE);

    mutex_lock(&mm->mmap_lock);
    vma = vma_find(mm, addr);
    if (!vma || oend > vma->end) {
        ret = -EFAULT;
        goto out;
    }
    if (vma->file || (vma->flags & VM_SHARED)) {
        ret = -EOPNOTSUPP;
        goto out;
    }
    if (nlen == olen) {
        ret = addr;
        goto out;
    }
    if (nlen < olen) {
        ret = vma_unmap(mm, RANGE_INIT(addr + nlen, oend));
        if (!ret)
            ret = addr;
        goto out;
    }
    if (nlen <= UVADDR_END - addr && range_allowed(addr, addr + nlen) &&
        oend == vma->end &&
        !vma_find_intersection(mm, RANGE_INIT(oend, addr + nlen))) {
        vma->end = addr + nlen;
        ret = addr;
        goto out;
    }
    ret = -ENOMEM;
    if (!(flags & MREMAP_MAYMOVE))
        goto out;
    naddr = find_unmapped(mm, 0, nlen);
    if (!naddr)
        goto out;
    ret = vma_move(mm, RANGE_INIT(addr, oend), RANGE_INIT(naddr, naddr + nlen));
    if (!ret)
        ret = naddr;
out:
    mutex_unlock(&mm->mmap_lock);
    return ret;
}

DEFINE_SYSCALL(munmap, vaddr_t, start, size_t, len)
{
    struct mm_struct *mm = current->mm;
    vaddr_t end;
    int ret = range_end(start, len, &end);

    if (ret)
        return ret;
    mutex_lock(&mm->mmap_lock);
    ret = vma_unmap(mm, RANGE_INIT(start, end));
    mutex_unlock(&mm->mmap_lock);
    return ret;
}

DEFINE_SYSCALL(mprotect, vaddr_t, start, size_t, len, unsigned long, prot)
{
    struct mm_struct *mm = current->mm;
    vaddr_t end;
    int ret;

    if (start & (PAGE_SIZE - 1))
        return -EINVAL;
    if (!len)
        return 0;
    if (prot & ~PROT_ALL)
        return -EINVAL;
    ret = range_end(start, len, &end);
    if (ret)
        return ret;
    mutex_lock(&mm->mmap_lock);
    ret = vma_protect(mm, RANGE_INIT(start, end), vm_prot(prot));
    mutex_unlock(&mm->mmap_lock);
    return ret;
}

DEFINE_SYSCALL(brk, vaddr_t, addr)
{
    struct mm_struct *mm = current->mm;
    vaddr_t old, start, end;

    mutex_lock(&mm->mmap_lock);
    old = mm->brk;
    if (addr < mm->sbrk || addr > USTACK_BOTTOM - PAGE_SIZE)
        goto out;
    start = ALIGN_UP(old, PAGE_SIZE);
    end = ALIGN_UP(addr, PAGE_SIZE);
    if (end > start) {
        struct vm_struct *vma;

        if (vma_find_intersection(mm, RANGE_INIT(start, end)))
            goto out;
        vma = vma_map(mm, RANGE_INIT(start, end), VM_READ | VM_WRITE);
        if (IS_ERR(vma))
            goto out;
    } else if (end < start) {
        if (vma_unmap(mm, RANGE_INIT(end, start)))
            goto out;
    }
    mm->brk = addr;
out:
    old = mm->brk;
    mutex_unlock(&mm->mmap_lock);
    return old;
}
