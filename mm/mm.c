#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/alloc.h>
#include <nuvix/vfs.h>
#include <nuvix/errno.h>
#include <asm/task.h>

struct mm_struct *mm_alloc(void)
{
    struct mm_struct *mm __free(kfree) =
        kmalloc(sizeof(*mm), ALLOC_WAIT | ALLOC_ZERO);
    int ret;

    if (!mm)
        return NULL;
    ret = pmap_create(&mm->pmap);
    if (ret)
        return NULL;
    refcount_set(&mm->urefs, 1);
    refcount_set(&mm->refs, 1);
    mutex_init(&mm->mmap_lock);
    mm->vma_tree = RB_ROOT;
    return move(mm);
}

void mm_get(struct mm_struct *mm)
{
    refcount_inc(&mm->urefs);
}

void mm_put(struct mm_struct *mm)
{
    struct vm_struct *pos, *next;

    might_sleep();
    if (!refcount_dec_and_test(&mm->urefs))
        return;
    for_each_vma_safe (pos, next, mm) {
        struct vm_struct *vma __free(vma) = pos;

        vma_unlink(vma);
        vma_remove(vma);
        pmap_unmap(&mm->pmap, RANGE_INIT(vma->start, vma->end));
    }
    mm_drop(mm);
}

void mm_grab(struct mm_struct *mm)
{
    refcount_inc(&mm->refs);
}

void mm_drop(struct mm_struct *mm)
{
    if (!refcount_dec_and_test(&mm->refs))
        return;
    Assert(!refcount_read(&mm->urefs), "freeing an mm with active urefs\n");
    pmap_destroy(&mm->pmap);
    kfree(mm);
}

static int mm_clone_vma(struct mm_struct *dst, struct mm_struct *src,
                        struct vm_struct *old)
{
    struct vm_struct *vma __free(vma) = vma_alloc();
    int ret;

    if (!vma)
        return -ENOMEM;
    *vma = *old;
    vma->mm = NULL;
    RB_CLEAR_NODE(&vma->node);
    INIT_LIST_HEAD(&vma->mnode);
    vma->file = fget(old->file);
    ret = vma_insert(dst, vma);
    if (WARN(ret, "mm_clone_vma failed to insert vma\n"))
        return ret;
    if (!(old->flags & VM_SHARED)) {
        ret = pmap_copy(&dst->pmap, &src->pmap,
                        RANGE_INIT(old->start, old->end));
        if (ret) {
            vma_remove(vma);
            pmap_unmap(&dst->pmap, RANGE_INIT(old->start, old->end));
            return ret;
        }
    }
    vma_link(vma);
    keep(vma);
    return 0;
}

int mm_clone(struct mm_struct *dst, struct mm_struct *src)
{
    struct vm_struct *old;
    int ret = 0;

    mutex_lock(&src->mmap_lock);
    dst->sbrk = src->sbrk;
    dst->brk = src->brk;
    for_each_vma (old, src) {
        ret = mm_clone_vma(dst, src, old);
        if (ret)
            goto out;
    }
    ret = arch_utask_prepare(dst);
out:
    mutex_unlock(&src->mmap_lock);
    return ret;
}
