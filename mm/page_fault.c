#include <nuvix/mm.h>
#include <nuvix/page.h>
#include <nuvix/pgtable.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>
#include <nuvix/tlb.h>

static struct page *fault_cache_page_read(struct inode *inode, loff_t offset)
{
    struct cache_page *cp __free(cache_page) = NULL;
    struct page *page;

    mutex_lock(&inode->mutex);
    if (offset >= inode->i_size) {
        page = ERR_PTR(-EIO);
        goto out;
    }
    mapping_get(&inode->i_mapping, (uint64_t)offset / PAGE_SIZE, 1, &cp);
    if (IS_ERR(cp)) {
        page = ERR_PTR(PTR_ERR(move(cp)));
        goto out;
    }
    page = cp->page;
    refcount_inc(&page->refcount);
out:
    mutex_unlock(&inode->mutex);
    return page;
}

static struct page *fault_cache_page_write(struct inode *inode, loff_t offset)
{
    struct cache_page *cp __free(cache_page) = NULL;
    struct page *page;

    mutex_lock(&inode->mutex);
    if (offset >= inode->i_size) {
        page = ERR_PTR(-EIO);
        goto out;
    }
    mapping_get(&inode->i_mapping, (uint64_t)offset / PAGE_SIZE, 1, &cp);
    if (IS_ERR(cp)) {
        page = ERR_PTR(PTR_ERR(move(cp)));
        goto out;
    }
    page = alloc_page();
    if (!page) {
        page = ERR_PTR(-ENOMEM);
        goto out;
    }
    mutex_lock(&cp->mutex);
    memcpy((void *)__va(page_to_phys(page)), mapping_data(cp), PAGE_SIZE);
    mutex_unlock(&cp->mutex);
out:
    mutex_unlock(&inode->mutex);
    return page;
}

static int read_file_page(struct file *file, loff_t offset, void *data)
{
    struct kiocb iocb = {.file = file, .pos = offset};
    struct iovec vec = {.iov_base = data, .iov_len = PAGE_SIZE};
    struct kiov iov;

    kiov_init(&iov, &vec, 1, PAGE_SIZE, false);
    while (iov.count) {
        ssize_t count = vfs_read(&iocb, &iov);

        if (count < 0)
            return (int)count;
        if (!count)
            return iov.count == PAGE_SIZE ? -EIO : 0;
    }
    return 0;
}

static int vma_file_offset(const struct vm_struct *vma, vaddr_t addr,
                           loff_t *offset)
{
    uint64_t delta = addr - vma->vm_start;

    if (vma->vm_offset > INT64_MAX || delta > INT64_MAX - vma->vm_offset)
        return -EINVAL;
    *offset = vma->vm_offset + delta;
    return 0;
}

static struct page *fault_read_file(struct file *file, loff_t offset)
{
    struct page *page __free(page) = NULL;
    void *data;
    int ret;

    if (file->f_inode->i_mapping.m_ops)
        return fault_cache_page_read(file->f_inode, offset);
    page = alloc_page();
    if (!page)
        return ERR_PTR(-ENOMEM);
    data = (void *)__va(page_to_phys(page));
    memset(data, 0, PAGE_SIZE);
    ret = read_file_page(file, offset, data);
    if (ret)
        return ERR_PTR(ret);
    return move(page);
}

static struct page *fault_write_file(struct file *file, loff_t offset)
{
    struct page *page __free(page) = NULL;
    void *data;
    int ret;

    if (file->f_inode->i_mapping.m_ops)
        return fault_cache_page_write(file->f_inode, offset);
    page = alloc_page();
    if (!page)
        return ERR_PTR(-ENOMEM);
    data = (void *)__va(page_to_phys(page));
    memset(data, 0, PAGE_SIZE);
    ret = read_file_page(file, offset, data);
    if (ret)
        return ERR_PTR(ret);
    return move(page);
}

static int fault_cow(struct vm_struct *vma, vaddr_t addr, paddr_t paddr)
{
    struct mm_struct *mm = vma->vm_mm;
    struct page *page __free(page) = NULL;
    struct page *old __free(page) = NULL;
    int ret;

    if (refcount_read(&phys_to_page(paddr)->refcount) == 1) {
        pgtable_protect_page(mm, addr, vma->vm_flags);
        flush_tlb_page(mm, addr);
        return 0;
    }

    page = alloc_page();
    if (!page)
        return -ENOMEM;
    memcpy((void *)__va(page_to_phys(page)), (void *)__va(paddr), PAGE_SIZE);
    (void)pgtable_unmap_page(mm, addr, &old);
    flush_tlb_page(mm, addr);
    ret = pgtable_map_page(mm, addr, page, vma->vm_flags);
    Assert(!ret, "COW remap requires existing page tables\n");
    keep(page);
    return ret;
}

static int fault_anon_missing(struct vm_struct *vma, vaddr_t addr)
{
    struct page *page __free(page) = NULL;
    int ret;

    if (vma->vm_flags & VM_SHARED)
        return -EINVAL;
    page = alloc_page();
    if (!page)
        return -ENOMEM;
    memset((void *)__va(page_to_phys(page)), 0, PAGE_SIZE);
    ret = pgtable_map_page(vma->vm_mm, addr, page, vma->vm_flags);
    if (!ret)
        keep(page);
    return ret;
}

static int fault_file_missing(struct mm_struct *mm, struct vm_struct *vma,
                              vaddr_t addr, unsigned long access,
                              struct file **filep)
{
    struct page *page __free(page) = NULL;
    unsigned long flags, pte_flags = 0;
    loff_t offset, cur_offset;
    paddr_t paddr;
    int ret;

    if ((vma->vm_flags & VM_SHARED) || vma->vm_file->f_ops->mmap)
        return -EINVAL;
    ret = vma_file_offset(vma, addr, &offset);
    if (ret)
        return ret;
    *filep = fget(vma->vm_file);
    mutex_unlock(&mm->mmap_lock);

    page = (access & VM_WRITE) ? fault_write_file(*filep, offset)
                               : fault_read_file(*filep, offset);

    mutex_lock(&mm->mmap_lock);
    if (IS_ERR(page))
        return PTR_ERR(move(page));

    vma = vma_find(mm, addr);
    if (!vma)
        return -EFAULT;
    if (!(vma->vm_flags & access))
        return -EACCES;
    if ((vma->vm_flags & VM_SHARED) || vma->vm_file != *filep ||
        vma_file_offset(vma, addr, &cur_offset) || cur_offset != offset)
        return 0;

    ret = pgtable_lookup(mm, addr, &paddr, &pte_flags);
    Assert(!ret || ret == -ENOENT, "fault requires a valid user address\n");
    if (ret != -ENOENT) {
        if ((access & VM_WRITE) && !(pte_flags & VM_WRITE))
            return fault_cow(vma, addr, paddr);
        local_flush_tlb_range(mm, RANGE_INIT(addr, addr + PAGE_SIZE));
        return 0;
    }

    flags = vma->vm_flags;
    if (!(access & VM_WRITE) && (*filep)->f_inode->i_mapping.m_ops)
        flags &= ~VM_WRITE;
    ret = pgtable_map_page(mm, addr, page, flags);
    if (!ret)
        keep(page);
    return ret;
}

int handle_page_fault(struct mm_struct *mm, vaddr_t addr, unsigned long access)
{
    struct file *file __free(fput) = NULL;
    struct vm_struct *vma;
    unsigned long pte_flags = 0;
    paddr_t paddr;
    int ret;

    mutex_lock(&mm->mmap_lock);
    vma = vma_find(mm, addr);
    if (!vma) {
        ret = -EFAULT;
        goto out;
    }
    if (!(vma->vm_flags & access)) {
        ret = -EACCES;
        goto out;
    }
    addr = ALIGN_DOWN(addr, (vaddr_t)PAGE_SIZE);
    ret = pgtable_lookup(mm, addr, &paddr, &pte_flags);
    Assert(!ret || ret == -ENOENT, "fault requires a valid user address\n");
    if (ret == -ENOENT) {
        if (vma->vm_file)
            ret = fault_file_missing(mm, vma, addr, access, &file);
        else
            ret = fault_anon_missing(vma, addr);
    } else if ((access & VM_WRITE) && !(pte_flags & VM_WRITE)) {
        ret = fault_cow(vma, addr, paddr);
    } else {
        local_flush_tlb_range(mm, RANGE_INIT(addr, addr + PAGE_SIZE));
    }
out:
    mutex_unlock(&mm->mmap_lock);
    return ret;
}
