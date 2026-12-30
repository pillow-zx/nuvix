#include <nuvix/alloc.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/page.h>
#include <nuvix/module.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/range.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>

#define FAULT_AROUND_PAGES 16U
#define FAULT_AROUND_BYTES (FAULT_AROUND_PAGES * PAGE_SIZE)

struct fault_ctx {
    struct mm_struct *mm;
    struct vm_struct *vma;
    struct file *file;
    vaddr_t addr;
    unsigned long access;
    unsigned long vma_flags;
    loff_t offset;
};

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

static inline loff_t vma_offset(const struct vm_struct *vma, vaddr_t addr)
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

static struct range fault_around_range(const struct vm_struct *vma,
                                       vaddr_t addr)
{
    vaddr_t start = ALIGN_DOWN(addr, FAULT_AROUND_BYTES);
    vaddr_t end = start + FAULT_AROUND_BYTES;

    if (end < start)
        end = vma->end;
    start = MAX(start, vma->start);
    end = MIN(end, vma->end);
    return RANGE_INIT(vma_offset(vma, start) >> PAGE_SHIFT,
                      vma_offset(vma, end) >> PAGE_SHIFT);
}

static void fault_around_map(struct mm_struct *mm, const struct vm_struct *vma,
                             const struct cache_page *primary,
                             struct cache_page *const *around,
                             unsigned int nr_around, unsigned long map_prot)
{
    size_t len = vma->end - vma->start;

    for (unsigned int i = 0; i < nr_around; ++i) {
        const struct cache_page *ac = around[i];
        uint64_t file_off = ac->index << PAGE_SHIFT;
        vaddr_t va;

        if (ac == primary || !(ac->state & CACHE_PAGE_CACHED))
            continue;
        if (file_off < vma->f_off || file_off - vma->f_off >= len)
            continue;
        va = vma->start + (file_off - vma->f_off);
        if (pmap_lookup(&mm->pmap, va, NULL, NULL))
            continue;
        if (pmap_map(&mm->pmap, va, page_to_phys(ac->page), map_prot))
            break;
    }
}

static struct cache_page *fault_cache_get(struct inode *inode, loff_t offset)
{
    struct cache_page *cp = NULL;
    uint64_t idx = (uint64_t)offset / PAGE_SIZE;

    if (offset >= inode->i_size)
        return ERR_PTR(-EIO);
    mapping_get(&inode->i_mapping, idx, 1, &cp);
    return cp;
}

static struct cache_page *fault_cache_read(struct file *file, loff_t offset,
                                           struct range range,
                                           struct cache_page **around,
                                           unsigned int *nr_around)
{
    struct inode *inode = file->f_inode;
    struct cache_page *cp = NULL;
    uint64_t idx = (uint64_t)offset / PAGE_SIZE;
    unsigned int ahead;
    bool issued;

    *nr_around = 0;
    mutex_lock(&inode->i_mutex);
    if (offset >= inode->i_size) {
        cp = ERR_PTR(-EIO);
        goto out;
    }
    ahead = file_readahead(file, idx, 1, inode->i_size);
    issued = mapping_get_ahead(&inode->i_mapping, idx, 1, ahead, &cp);
    file_readahead_update(file, idx, 1, ahead, issued);
    if (!IS_ERR(cp)) {
        uint64_t pages =
            ALIGN_UP((uint64_t)inode->i_size, PAGE_SIZE) >> PAGE_SHIFT;

        range.end = MIN(range.end, pages);
        *nr_around = mapping_find_range(&inode->i_mapping, range, around,
                                        FAULT_AROUND_PAGES);
    }
out:
    mutex_unlock(&inode->i_mutex);
    return cp;
}

static struct cache_page *fault_cache_write(struct inode *inode, loff_t offset)
{
    struct cache_page *cp __free(cache_page) = NULL;
    uint64_t idx = (uint64_t)offset / PAGE_SIZE;
    int ret;

    mutex_lock(&inode->i_mutex);
    cp = fault_cache_get(inode, offset);
    if (IS_ERR(cp))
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
    struct cache_page *cp __free(cache_page) = NULL;
    struct page *page;

    mutex_lock(&inode->i_mutex);
    cp = fault_cache_get(inode, offset);
    mutex_unlock(&inode->i_mutex);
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
    int ret;

    if (file->f_inode->i_mapping.m_ops)
        return fault_cache_copy(file->f_inode, offset);
    page = alloc_page(ALLOC_WAIT | ALLOC_ZERO);
    if (!page)
        return ERR_PTR(-ENOMEM);
    ret = fault_file_read(file, offset, page_to_virt(page));
    if (ret)
        return ERR_PTR(ret);
    return move(page);
}

static int fault_relock(struct fault_ctx *ctx)
{
    struct vm_struct *vma;

    mutex_lock(&ctx->mm->mmap_lock);
    ctx->vma = NULL;
    vma = vma_find(ctx->mm, ctx->addr);
    if (!vma)
        return -EFAULT;
    if (!(vma->flags & ctx->access))
        return -EACCES;
    if ((vma->flags & VM_SHARED) != ctx->vma_flags || vma->file != ctx->file ||
        vma_offset(vma, ctx->addr) != ctx->offset)
        return 0;
    ctx->vma = vma;
    return 0;
}

static int fault_file_shared(struct fault_ctx *ctx)
{
    struct inode *inode = ctx->file->f_inode;
    struct mapping *m = &inode->i_mapping;
    struct cache_page *cp __free(cache_page) = NULL;
    unsigned int need = CACHE_PAGE_CACHED;
    int ret;

    mutex_unlock(&ctx->mm->mmap_lock);
    mapping_balance(m);
    cp = fault_cache_write(inode, ctx->offset);
    ret = fault_relock(ctx);

    if (IS_ERR(cp))
        return PTR_ERR(move(cp));
    if (ret || !ctx->vma)
        return ret;

    if (!(m->m_flags & MAPPING_UNEVICTABLE))
        need |= CACHE_PAGE_DIRTY;
    mutex_lock(&m->m_cmutex);
    mutex_lock(&m->m_mmutex);
    if ((cp->state & need) == need)
        ret = pmap_map(&ctx->mm->pmap, ctx->addr, page_to_phys(cp->page),
                       ctx->vma->flags & VM_ACCESS);
    mutex_unlock(&m->m_mmutex);
    mutex_unlock(&m->m_cmutex);
    return ret;
}

static int fault_file_direct(struct fault_ctx *ctx)
{
    struct inode *inode = ctx->file->f_inode;
    struct mapping *m = &inode->i_mapping;
    struct cache_page *cp __free(cache_page) = NULL;

    struct cache_page *around[FAULT_AROUND_PAGES];
    struct range range = fault_around_range(ctx->vma, ctx->addr);
    unsigned int nr_around = 0;

    unsigned long prot;
    int ret;

    mutex_unlock(&ctx->mm->mmap_lock);
    cp = fault_cache_read(ctx->file, ctx->offset, range, around, &nr_around);
    ret = fault_relock(ctx);

    if (IS_ERR(cp)) {
        ret = PTR_ERR(move(cp));
        goto out;
    }
    if (ret || !ctx->vma)
        goto out;
    if (!(ctx->vma_flags & VM_SHARED) &&
        fault_anon_try(ctx->vma, ctx->addr, ctx->access, &ret))
        goto out;

    prot = (ctx->vma->flags & VM_ACCESS) & ~PMAP_W;
    mutex_lock(&m->m_cmutex);
    mutex_lock(&m->m_mmutex);
    if (cp->state & CACHE_PAGE_CACHED) {
        ret = pmap_map(&ctx->mm->pmap, ctx->addr, page_to_phys(cp->page), prot);
        if (!ret && nr_around)
            fault_around_map(ctx->mm, ctx->vma, cp, around, nr_around, prot);
    }
    mutex_unlock(&m->m_mmutex);
    mutex_unlock(&m->m_cmutex);
out:
    for (unsigned int i = 0; i < nr_around; ++i)
        mapping_put(around[i]);
    return ret;
}

static int fault_file_private(struct fault_ctx *ctx)
{
    struct mapping *m = NULL;
    struct page *page __free(page) = NULL;
    int ret;

    mutex_unlock(&ctx->mm->mmap_lock);

    if (ctx->file->f_inode->i_mapping.m_ops)
        m = &ctx->file->f_inode->i_mapping;
    page = fault_file_copy(ctx->file, ctx->offset);
    ret = fault_relock(ctx);

    if (IS_ERR(page))
        return PTR_ERR(move(page));
    if (ret || !ctx->vma)
        return ret;
    if (fault_anon_try(ctx->vma, ctx->addr, ctx->access, &ret))
        return ret;

    page->type = PAGE_ANON;
    if (m)
        mutex_lock(&m->m_mmutex);
    ret = pmap_map(&ctx->mm->pmap, ctx->addr, page_to_phys(page),
                   ctx->vma->flags & VM_ACCESS);
    if (m)
        mutex_unlock(&m->m_mmutex);
    if (!ret)
        keep(page);
    return ret;
}

static int fault_file(struct mm_struct *mm, struct vm_struct *vma, vaddr_t addr,
                      unsigned long access, struct file **filep)
{
    struct fault_ctx ctx;

    if (vma->file->f_ops->fault) {
        paddr_t paddr;
        int ret;

        ret = vma->file->f_ops->fault(vma->file, vma_offset(vma, addr), &paddr);
        if (ret)
            return ret;
        return pmap_map(&mm->pmap, addr, paddr, vma->flags & VM_ACCESS);
    }

    *filep = fget(vma->file);
    ctx = (struct fault_ctx){
        .mm = mm,
        .vma = vma,
        .file = *filep,
        .addr = addr,
        .access = access,
        .vma_flags = vma->flags & VM_SHARED,
        .offset = vma_offset(vma, addr),
    };

    if ((ctx.vma_flags & VM_SHARED) && (access & VM_WRITE))
        return fault_file_shared(&ctx);
    if ((ctx.vma_flags & VM_SHARED) ||
        (!(access & VM_WRITE) && ctx.file->f_inode->i_mapping.m_ops))
        return fault_file_direct(&ctx);
    return fault_file_private(&ctx);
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
