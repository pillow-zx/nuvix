#include <nuvix/mm.h>
#include <nuvix/layout.h>
#include <nuvix/slab.h>
#include <nuvix/errno.h>
#include <nuvix/assert.h>
#include <nuvix/page.h>
#include <nuvix/pgtable.h>
#include <nuvix/tlb.h>
#include <nuvix/vfs.h>
#include <nuvix/math.h>

#define UNMAP_BATCH_PAGES 32

struct unmaps {
    struct page *pages[UNMAP_BATCH_PAGES];
    size_t nr_pages;
    struct range range;
};

static void unmaps_flush(struct mm_struct *mm, struct unmaps *batch)
{
    if (range_empty(batch->range))
        return;
    flush_tlb_range(mm, batch->range);
    for (size_t i = 0; i < batch->nr_pages; ++i)
        free_page(batch->pages[i]);
    batch->nr_pages = 0;
    range_reset(&batch->range);
}

struct vm_struct *vma_alloc(void)
{
    struct vm_struct *vma __free(kfree) = kzalloc(sizeof(*vma));

    if (!vma)
        return NULL;
    RB_CLEAR_NODE(&vma->vm_node);
    return move(vma);
}

void vma_free(struct vm_struct *vma)
{
    Assert(!vma->vm_mm && RB_EMPTY_NODE(&vma->vm_node),
           "VMA free requires a detached VMA\n");
    fput(vma->vm_file);
    kfree(vma);
}

struct vm_struct *vma_find(struct mm_struct *mm, vaddr_t addr)
{
    struct rb_node *node = mm->vma_tree.rb_node;

    while (node) {
        struct vm_struct *vma = rb_entry(node, struct vm_struct, vm_node);

        if (addr < vma->vm_start)
            node = node->rb_left;
        else if (addr >= vma->vm_end)
            node = node->rb_right;
        else
            return vma;
    }
    return NULL;
}

struct vm_struct *vma_find_intersection(struct mm_struct *mm,
                                        struct range range)
{
    struct rb_node *node = mm->vma_tree.rb_node;
    struct vm_struct *found = NULL;

    while (node) {
        struct vm_struct *vma = rb_entry(node, struct vm_struct, vm_node);

        if (range.start >= vma->vm_end) {
            node = node->rb_right;
        } else {
            if (vma->vm_start < range.end)
                found = vma;
            node = node->rb_left;
        }
    }
    return found;
}

int vma_insert(struct mm_struct *mm, struct vm_struct *vma)
{
    struct rb_node **link = &mm->vma_tree.rb_node;
    struct rb_node *parent = NULL;

    Assert(!vma->vm_mm && RB_EMPTY_NODE(&vma->vm_node),
           "VMA insert requires a detached VMA\n");
    if (vma->vm_start < UVADDR_START || vma->vm_end > UVADDR_END ||
        vma->vm_start >= vma->vm_end ||
        ((vma->vm_start | vma->vm_end) & (PAGE_SIZE - 1)) ||
        (vma->vm_flags & ~(VM_READ | VM_WRITE | VM_EXEC | VM_SHARED)))
        return -EINVAL;

    while (*link) {
        struct vm_struct *queued = rb_entry(*link, struct vm_struct, vm_node);

        parent = *link;
        if (vma->vm_end <= queued->vm_start)
            link = &parent->rb_left;
        else if (vma->vm_start >= queued->vm_end)
            link = &parent->rb_right;
        else
            return -EEXIST;
    }
    vma->vm_mm = mm;
    rb_link_node(&vma->vm_node, parent, link);
    rb_insert_color(&vma->vm_node, &mm->vma_tree);
    return 0;
}

void vma_remove(struct vm_struct *vma)
{
    Assert(vma->vm_mm && !RB_EMPTY_NODE(&vma->vm_node),
           "VMA remove requires a linked VMA\n");
    rb_erase(&vma->vm_node, &vma->vm_mm->vma_tree);
    RB_CLEAR_NODE(&vma->vm_node);
    vma->vm_mm = NULL;
}

struct vm_struct *map_range(struct mm_struct *mm, struct range range,
                            unsigned long vm_flags)
{
    struct vm_struct *vma __free(vma) = vma_alloc();
    int ret;

    if (!vma)
        return ERR_PTR(-ENOMEM);
    vma->vm_start = range.start;
    vma->vm_end = range.end;
    vma->vm_flags = vm_flags;
    ret = vma_insert(mm, vma);
    if (ret)
        return ERR_PTR(ret);
    return move(vma);
}

static void vma_split(struct vm_struct *vma, vaddr_t addr,
                      struct vm_struct *right)
{
    int ret;

    *right = *vma;
    right->vm_mm = NULL;
    RB_CLEAR_NODE(&right->vm_node);
    right->vm_start = addr;
    if (right->vm_file) {
        fget(right->vm_file);
        right->vm_offset += addr - vma->vm_start;
    }
    vma->vm_end = addr;
    ret = vma_insert(vma->vm_mm, right);
    Assert(!ret, "failed to insert split VMA\n");
}

static int split_range(struct mm_struct *mm, struct range range)
{
    struct vm_struct *left __free(vma) = NULL;
    struct vm_struct *right __free(vma) = NULL;
    struct vm_struct *first = vma_find(mm, range.start);
    struct vm_struct *last = vma_find(mm, range.end - 1);

    Assert(mm->mmap_lock.owner == current && !range_empty(range) &&
               !((range.start | range.end) & (PAGE_SIZE - 1)),
           "range modification requires locked, aligned bounds\n");
    if (first && first->vm_start < range.start) {
        left = vma_alloc();
        if (!left)
            return -ENOMEM;
    }
    if (last && range.end < last->vm_end) {
        right = vma_alloc();
        if (!right)
            return -ENOMEM;
    }
    if (left)
        vma_split(first, range.start, move(left));
    if (right)
        vma_split(vma_find(mm, range.end - 1), range.end, move(right));
    return 0;
}

int unmap_range(struct mm_struct *mm, struct range range)
{
    struct unmaps batch = {0};
    struct vm_struct *pos, *next;
    int ret = split_range(mm, range);

    if (ret)
        return ret;
    for_each_vma_range_safe (pos, next, mm, range) {
        struct vm_struct *vma __free(vma) = pos;

        vma_remove(vma);
        for (vaddr_t addr = vma->vm_start; addr < vma->vm_end;
             addr += PAGE_SIZE) {
            struct page *page = NULL;

            if (!pgtable_unmap_page(mm, addr, &page))
                continue;
            range_extend(&batch.range, addr, addr + PAGE_SIZE);
            if (!page)
                continue;
            batch.pages[batch.nr_pages++] = page;
            if (batch.nr_pages == UNMAP_BATCH_PAGES)
                unmaps_flush(mm, &batch);
        }
    }
    unmaps_flush(mm, &batch);
    return 0;
}

int move_range(struct mm_struct *mm, struct range old, struct range new)
{
    struct vm_struct *vma = vma_find(mm, old.start);
    struct vm_struct *left __free(vma) = NULL;
    struct vm_struct *right __free(vma) = NULL;
    size_t len = range_len(old);
    int ret;

    Assert(mm->mmap_lock.owner == current && vma && !vma->vm_file &&
               !range_empty(old) && old.end <= vma->vm_end &&
               range_len(new) >= len,
           "range move requires a locked anonymous VMA and sufficient space\n");
    if (vma->vm_start < old.start) {
        left = vma_alloc();
        if (!left)
            return -ENOMEM;
    }
    if (old.end < vma->vm_end) {
        right = vma_alloc();
        if (!right)
            return -ENOMEM;
    }
    ret = pgtable_move(mm, old.start, new.start, len);
    if (ret)
        return ret;
    if (left) {
        vma_split(vma, old.start, move(left));
        vma = vma_find(mm, old.start);
    }
    if (right)
        vma_split(vma, old.end, move(right));
    vma_remove(vma);
    vma->vm_start = new.start;
    vma->vm_end = new.end;
    ret = vma_insert(mm, vma);
    Assert(!ret, "failed to insert moved VMA\n");
    return 0;
}

int protect_range(struct mm_struct *mm, struct range range,
                  unsigned long vm_flags)
{
    DEFINE_RANGE(flush, 0, 0);
    vaddr_t addr = range.start;
    int ret = split_range(mm, range);

    if (ret)
        return ret;
    if (vm_flags & VM_EXEC)
        flush_icache_all();
    while (addr < range.end) {
        struct vm_struct *vma = vma_find(mm, addr);

        if (!vma) {
            ret = -ENOMEM;
            break;
        }
        vma->vm_flags = vm_flags;
        for (; addr < vma->vm_end; addr += PAGE_SIZE) {
            if (pgtable_protect_page(mm, addr, vm_flags))
                range_extend(&flush, addr, addr + PAGE_SIZE);
        }
    }
    if (!range_empty(flush))
        flush_tlb_range(mm, flush);
    return ret;
}
