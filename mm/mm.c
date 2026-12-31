#include <nuvix/anon.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/alloc.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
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
    radix_init(&mm->privanon);
    return move(mm);
}

void mm_get(struct mm_struct *mm)
{
    if (likely(mm))
        refcount_inc(&mm->urefs);
}

void mm_put(struct mm_struct *mm)
{
    struct vm_struct *pos, *next;

    if (unlikely(!mm))
        return;
    might_sleep();
    if (!refcount_dec_and_test(&mm->urefs))
        return;
    for_each_vma_safe (pos, next, mm) {
        struct vm_struct *vma __free(vma) = pos;

        vma_unlink(vma);
    }
    if (WARN(!radix_empty(&mm->privanon), "orphaned private pages\n")) {
        struct range range = RANGE_INIT(UVADDR_START, USTACK_TOP);

        pmap_unmap(&mm->pmap, range);
        anon_unmap(mm, range);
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

static int vma_clone(struct mm_struct *dst, struct vm_struct *old)
{
    struct vm_struct *vma __free(vma) = vma_alloc();
    int ret;

    if (!vma)
        return -ENOMEM;
    vma_copy(vma, old);
    ret = vma_insert(dst, vma);
    if (WARN(ret, "vma_clone failed to insert vma\n"))
        return ret;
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
        ret = vma_clone(dst, old);
        if (ret)
            goto out;
    }
    ret = anon_clone(dst, src);
    if (ret)
        goto out;
    ret = arch_utask_prepare(dst);
    if (ret)
        goto out;
    for_each_vma (old, src) {
        if (!(old->flags & VM_SHARED) && (old->flags & VM_WRITE))
            pmap_wrprotect(&src->pmap, RANGE_INIT(old->start, old->end));
    }
out:
    mutex_unlock(&src->mmap_lock);
    return ret;
}
