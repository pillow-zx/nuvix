#include <nuvix/anon.h>
#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/errno.h>
#include <nuvix/vmstat.h>

struct page *anon_lookup(struct mm_struct *mm, vaddr_t addr)
{
    return radix_lookup(&mm->privanon, addr >> PAGE_SHIFT);
}

int anon_install(struct vm_struct *vma, vaddr_t addr, struct page *page)
{
    struct mm_struct *mm = vma->mm;
    struct radix_tree *pages = &mm->privanon;
    uint64_t index = addr >> PAGE_SHIFT;
    struct page *old = radix_lookup(pages, index);
    int ret;

    if (WARN(vma->flags & VM_SHARED, "private page in shared VMA\n") ||
        WARN(page == old, "reinstalling the same anonymous page\n"))
        return -EINVAL;
    if (!old) {
        ret = radix_insert(pages, index, page);
        if (ret)
            return ret;
    }
    ret = pmap_map(&mm->pmap, addr, page_to_phys(page), vma->flags & VM_ACCESS);
    if (ret) {
        if (!old)
            radix_remove(pages, index);
        return ret;
    }
    page->type = PAGE_PRIVANON;
    vmstat_inc(VMSTAT_PRIVANON);
    if (old) {
        radix_replace(pages, index, page);
        free_pages(old);
    }
    return 0;
}

int anon_clone(struct mm_struct *dst, struct mm_struct *src)
{
    DEFINE_RADIX_ITER(iter, &src->privanon, RANGE_ALL, RADIX_PRESENT);
    struct page *page;

    radix_for_each (iter, page) {
        int ret = radix_insert(&dst->privanon, iter.index, page);

        if (ret)
            return ret;
        refcount_inc(&page->refcount);
    }
    return 0;
}

static inline struct range page_range(struct range range)
{
    return RANGE_INIT(range.start >> PAGE_SHIFT, range.end >> PAGE_SHIFT);
}

static void anon_purge(struct radix_tree *pages, struct range range)
{
    DEFINE_RADIX_ITER(iter, pages, range, RADIX_PRESENT);
    struct page *page;

    radix_for_each (iter, page) {
        radix_remove(pages, iter.index);
        free_pages(page);
    }
}

void anon_unmap(struct mm_struct *mm, struct range range)
{
    anon_purge(&mm->privanon, page_range(range));
}

int anon_move(struct mm_struct *mm, struct range old, struct range new)
{
    struct radix_tree *pages = &mm->privanon;
    struct range from = page_range(old);
    struct range to = page_range(new);
    DEFINE_RADIX_ITER(iter, pages, from, RADIX_PRESENT);
    struct page *page;

    if (WARN(range_overlaps(old, new), "overlapping anonymous move\n"))
        return -EINVAL;
    radix_for_each (iter, page) {
        uint64_t index = to.start + (iter.index - from.start);
        int ret = radix_insert(pages, index, page);

        if (ret) {
            anon_purge(pages, RANGE_INIT(to.start, index));
            return ret;
        }
        refcount_inc(&page->refcount);
    }
    pmap_unmap(&mm->pmap, old);
    anon_unmap(mm, old);
    return 0;
}

struct amapping *amapping_alloc(void)
{
    struct amapping *map = kmalloc(sizeof(*map), ALLOC_WAIT | ALLOC_ZERO);

    if (!map)
        return NULL;
    refcount_set(&map->refs, 1);
    mutex_init(&map->lock);
    radix_init(&map->pages);
    INIT_LIST_HEAD(&map->vmas);
    return map;
}

void amapping_get(struct amapping *map)
{
    refcount_inc(&map->refs);
}

void amapping_put(struct amapping *map)
{
    if (!refcount_dec_and_test(&map->refs))
        return;
    if (WARN(!list_empty(&map->vmas), "destroying mapped amapping\n"))
        return;
    if (WARN(!radix_empty(&map->pages), "orphaned shared pages\n"))
        anon_purge(&map->pages, RANGE_ALL);
    kfree(map);
}

void amapping_link_locked(struct vm_struct *vma)
{
    struct amapping *map = vma->shanon;
    struct vm_struct *pos;

    WARN(!(vma->flags & VM_SHARED) || vma->file,
         "invalid shared anonymous VMA\n");
    if (WARN(!list_empty(&vma->mnode), "VMA already linked\n"))
        return;
    list_for_each_entry (pos, &map->vmas, mnode) {
        if (pos->offset >= vma->offset) {
            list_add_tail(&vma->mnode, &pos->mnode);
            return;
        }
    }
    list_add_tail(&vma->mnode, &map->vmas);
}

static inline struct range amapping_range(const struct vm_struct *vma)
{
    return page_range(
        RANGE_INIT(vma->offset, vma->offset + (vma->end - vma->start)));
}

void amapping_unlink_locked(struct vm_struct *vma)
{
    struct amapping *map = vma->shanon;
    struct range remaining = amapping_range(vma);
    struct vm_struct *pos;

    list_del_init(&vma->mnode);
    list_for_each_entry (pos, &map->vmas, mnode) {
        struct range covered = amapping_range(pos);

        if (covered.start >= remaining.end)
            break;
        if (covered.end <= remaining.start)
            continue;
        if (covered.start > remaining.start)
            anon_purge(&map->pages, RANGE_INIT(remaining.start, covered.start));
        remaining.start = covered.end;
        if (range_empty(remaining))
            return;
    }
    anon_purge(&map->pages, remaining);
}

int amapping_fault(struct vm_struct *vma, vaddr_t addr)
{
    struct amapping *map = vma->shanon;
    uint64_t index = (vma->offset + (addr - vma->start)) >> PAGE_SHIFT;
    struct page *page;
    bool created = false;
    int ret;

    mutex_lock(&map->lock);
    page = radix_lookup(&map->pages, index);
    if (!page) {
        page = alloc_page(ALLOC_WAIT | ALLOC_ZERO);
        if (!page) {
            ret = -ENOMEM;
            goto out;
        }
        ret = radix_insert(&map->pages, index, page);
        if (ret) {
            free_pages(page);
            goto out;
        }
        created = true;
    }
    ret = pmap_map(&vma->mm->pmap, addr, page_to_phys(page),
                   vma->flags & VM_ACCESS);
    if (!created)
        goto out;
    if (ret) {
        radix_remove(&map->pages, index);
        free_pages(page);
        goto out;
    }
    page->type = PAGE_SHANON;
    vmstat_inc(VMSTAT_SHANON);
out:
    mutex_unlock(&map->lock);
    return ret;
}
