#include <nuvix/alloc.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/page.h>
#include <nuvix/module.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>

static paddr_t kzero;

static int zero_page_init(void)
{
    struct page *page = alloc_page(ALLOC_NOWAIT | ALLOC_ZERO);

    if (!page)
        return -ENOMEM;
    kzero = page_to_phys(page);
    return 0;
}
MODULE_INIT(zero_page_init, 30);

static inline loff_t vma_file_off(const struct vm_struct *vma, vaddr_t addr)
{
    return (loff_t)(vma->f_off + (addr - vma->start));
}

static int fault_anon_existing(struct vm_struct *vma, vaddr_t addr,
                               unsigned long access, struct page *page)
{
    struct mm_struct *mm = vma->mm;
    unsigned long prot = vma->flags & VM_ACCESS;
    struct page *copy __free(page) = NULL;
    int ret;

    if (!(access & VM_WRITE)) {
        if (refcount_read(&page->refcount) > 1)
            prot &= ~PMAP_W;
        return pmap_map(&mm->pmap, addr, page_to_phys(page), prot);
    }

    if (refcount_read(&page->refcount) == 1)
        return pmap_map(&mm->pmap, addr, page_to_phys(page), prot);

    copy = alloc_page(ALLOC_WAIT);
    if (!copy)
        return -ENOMEM;
    memcpy(page_to_virt(copy), page_to_virt(page), PAGE_SIZE);
    copy->type = PAGE_ANON;
    ret = pmap_map(&mm->pmap, addr, page_to_phys(copy), prot);
    if (!ret)
        keep(copy);
    return ret;
}

static bool fault_anon_try(struct vm_struct *vma, vaddr_t addr,
                           unsigned long access, int *ret)
{
    paddr_t paddr;
    struct page *page;

    if (!pmap_lookup(&vma->mm->pmap, addr, &paddr, NULL))
        return false;
    page = phys_to_page(paddr);
    if (!page || page->type != PAGE_ANON)
        return false;
    *ret = fault_anon_existing(vma, addr, access, page);
    return true;
}

static int fault_anon(struct vm_struct *vma, vaddr_t addr, unsigned long access)
{
    unsigned long prot = vma->flags & VM_ACCESS;
    struct page *page __free(page) = NULL;
    int ret;

    if (!(access & VM_WRITE))
        return pmap_map(&vma->mm->pmap, addr, kzero, prot & ~PMAP_W);

    page = alloc_page(ALLOC_WAIT | ALLOC_ZERO);
    if (!page)
        return -ENOMEM;
    page->type = PAGE_ANON;
    ret = pmap_map(&vma->mm->pmap, addr, page_to_phys(page), prot);
    if (!ret)
        keep(page);
    return ret;
}

static int fault_file_read(struct file *file, loff_t offset, void *data)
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

static struct cache_page *fault_cache_get(struct inode *inode, loff_t offset,
                                          bool write)
{
    struct cache_page *cp __free(cache_page) = NULL;
    uint64_t idx = (uint64_t)offset / PAGE_SIZE;
    int ret;

    mutex_lock(&inode->i_mutex);
    if (offset >= inode->i_size) {
        cp = ERR_PTR(-EIO);
        goto out;
    }
    mapping_get(&inode->i_mapping, idx, 1, &cp);
    if (IS_ERR(cp) || !write)
        goto out;
    ret = inode->i_mapping.m_ops->mkwrite
              ? inode->i_mapping.m_ops->mkwrite(&inode->i_mapping, idx)
              : 0;
    if (ret) {
        mapping_put(move(cp));
        cp = ERR_PTR(ret);
        goto out;
    }
    mutex_lock(&cp->mutex);
    mapping_dirty(cp);
    mutex_unlock(&cp->mutex);
out:
    mutex_unlock(&inode->i_mutex);
    return move(cp);
}

static struct page *fault_cache_copy(struct inode *inode, loff_t offset)
{
    struct cache_page *cp __free(cache_page) =
        fault_cache_get(inode, offset, false);
    struct page *page;

    if (IS_ERR(cp))
        return ERR_PTR(PTR_ERR(move(cp)));
    page = alloc_page(ALLOC_WAIT);
    if (!page)
        return ERR_PTR(-ENOMEM);
    mutex_lock(&cp->mutex);
    memcpy(page_to_virt(page), mapping_data(cp), PAGE_SIZE);
    mutex_unlock(&cp->mutex);
    return page;
}

static struct page *fault_file_copy(struct file *file, loff_t offset)
{
    struct page *page __free(page) = NULL;
    void *data;
    int ret;

    if (file->f_inode->i_mapping.m_ops)
        return fault_cache_copy(file->f_inode, offset);
    page = alloc_page(ALLOC_WAIT | ALLOC_ZERO);
    if (!page)
        return ERR_PTR(-ENOMEM);
    data = page_to_virt(page);
    ret = fault_file_read(file, offset, data);
    if (ret)
        return ERR_PTR(ret);
    return move(page);
}

static int fault_file(struct mm_struct *mm, struct vm_struct *vma, vaddr_t addr,
                      unsigned long access, struct file **filep)
{
    struct cache_page *cp __free(cache_page) = NULL;
    struct page *page __free(page) = NULL;
    unsigned long prot;
    loff_t offset = vma_file_off(vma, addr);
    bool shared;
    bool direct;
    int ret;

    if (vma->file->f_ops->fault) {
        paddr_t paddr;

        ret = vma->file->f_ops->fault(vma->file, (uint64_t)offset, &paddr);
        if (ret)
            return ret;
        return pmap_map(&mm->pmap, addr, paddr, vma->flags & VM_ACCESS);
    }
    shared = !!(vma->flags & VM_SHARED);
    *filep = fget(vma->file);
    direct =
        shared || (!(access & VM_WRITE) && (*filep)->f_inode->i_mapping.m_ops);
    mutex_unlock(&mm->mmap_lock);

    if (direct) {
        bool write = shared && (access & VM_WRITE);

        if (write)
            mapping_balance(&(*filep)->f_inode->i_mapping);
        cp = fault_cache_get((*filep)->f_inode, offset, write);
        ret = IS_ERR(cp) ? PTR_ERR(move(cp)) : 0;
    } else {
        page = fault_file_copy(*filep, offset);
        ret = IS_ERR(page) ? PTR_ERR(move(page)) : 0;
    }

    mutex_lock(&mm->mmap_lock);
    if (ret)
        return ret;

    vma = vma_find(mm, addr);
    if (!vma)
        return -EFAULT;
    if (!(vma->flags & access))
        return -EACCES;
    if (!!(vma->flags & VM_SHARED) != shared || vma->file != *filep ||
        vma_file_off(vma, addr) != offset)
        return 0;

    if (!shared && fault_anon_try(vma, addr, access, &ret))
        return ret;

    prot = vma->flags & VM_ACCESS;
    if (direct) {
        struct mapping *m = &(*filep)->f_inode->i_mapping;
        unsigned int need = CACHE_PAGE_CACHED;
        unsigned long map_prot =
            (shared && (access & VM_WRITE)) ? prot : (prot & ~PMAP_W);

        if (shared && (access & VM_WRITE) && !(m->flags & MAPPING_UNEVICTABLE))
            need |= CACHE_PAGE_DIRTY;
        mutex_lock(&m->map_lock);
        if ((cp->state & need) == need)
            ret = pmap_map(&mm->pmap, addr, page_to_phys(cp->page), map_prot);
        mutex_unlock(&m->map_lock);
        return ret;
    }

    struct mapping *m = (*filep)->f_inode->i_mapping.m_ops
                            ? &(*filep)->f_inode->i_mapping
                            : NULL;

    page->type = PAGE_ANON;
    if (m)
        mutex_lock(&m->map_lock);
    ret = pmap_map(&mm->pmap, addr, page_to_phys(page), prot);
    if (m)
        mutex_unlock(&m->map_lock);
    if (!ret)
        keep(page);
    return ret;
}

int handle_page_fault(struct mm_struct *mm, vaddr_t addr, unsigned long access)
{
    struct file *file __free(fput) = NULL;
    struct vm_struct *vma;
    int ret;

    mutex_lock(&mm->mmap_lock);
    vma = vma_find(mm, addr);
    if (!vma) {
        ret = -EFAULT;
        goto out;
    }
    if (!(vma->flags & access)) {
        ret = -EACCES;
        goto out;
    }
    addr = ALIGN_DOWN(addr, PAGE_SIZE);
    if (!(vma->flags & VM_SHARED) && fault_anon_try(vma, addr, access, &ret))
        goto out;
    if (vma->file)
        ret = fault_file(mm, vma, addr, access, &file);
    else
        ret = fault_anon(vma, addr, access);
out:
    mutex_unlock(&mm->mmap_lock);
    return ret;
}
