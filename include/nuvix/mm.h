#ifndef _NUVIX_MM_H
#define _NUVIX_MM_H

#include <nuvix/ctypes.h>
#include <nuvix/refcount.h>
#include <nuvix/cleanup.h>
#include <nuvix/mutex.h>
#include <nuvix/list.h>
#include <nuvix/rbtree.h>
#include <nuvix/radix.h>
#include <nuvix/range.h>
#include <nuvix/bitops.h>
#include <nuvix/pmap.h>

#define VM_READ          PMAP_R
#define VM_WRITE         PMAP_W
#define VM_EXEC          PMAP_X
#define VM_SHARED        BIT(3)
#define VM_ACCESS        (VM_READ | VM_WRITE | VM_EXEC)
#define VM_ALL           (VM_ACCESS | VM_SHARED)

#define PROT_NONE        0x0
#define PROT_READ        0x1
#define PROT_WRITE       0x2
#define PROT_EXEC        0x4
#define PROT_ALL         (PROT_READ | PROT_WRITE | PROT_EXEC)

#define MAP_SHARED       0x01
#define MAP_PRIVATE      0x02
#define MAP_FIXED        0x10
#define MAP_ANONYMOUS    0x20

#define MREMAP_MAYMOVE   1
#define MREMAP_FIXED     2
#define MREMAP_DONTUNMAP 4

struct mm_struct {
    refcount_t urefs;
    refcount_t refs;

    struct mutex mmap_lock;
    struct rb_root vma_tree;
    struct radix_tree privanon;
    vaddr_t sbrk;
    vaddr_t brk;

    struct pmap pmap;
};

struct vm_struct {
    struct mm_struct *mm;
    vaddr_t start;
    vaddr_t end;
    unsigned long flags;
    struct rb_node node;
    struct file *file;
    struct amapping *shanon;
    uint64_t offset;
    struct list_head mnode;
};

struct mm_struct *mm_alloc(void);
int mm_clone(struct mm_struct *dst, struct mm_struct *src);

void mm_get(struct mm_struct *mm);
void mm_put(struct mm_struct *mm);
DECLARE_FREE(mm_put, struct mm_struct *, mm_put(_T));

void mm_grab(struct mm_struct *mm);
void mm_drop(struct mm_struct *mm);
DECLARE_FREE(mm_drop, struct mm_struct *, if (_T) mm_drop(_T));

struct vm_struct *vma_alloc(void);
void vma_copy(struct vm_struct *dst, const struct vm_struct *src);
void vma_free(struct vm_struct *vma);
DECLARE_FREE(vma, struct vm_struct *, if (_T) vma_free(_T));

struct vm_struct *vma_find(struct mm_struct *mm, vaddr_t addr);
struct vm_struct *vma_find_intersection(struct mm_struct *mm,
                                        struct range range);

static inline struct vm_struct *vma_next(const struct vm_struct *vma)
{
    return rb_entry_safe(rb_next(&vma->node), struct vm_struct, node);
}

static inline struct vm_struct *vma_range_next(const struct vm_struct *vma,
                                               vaddr_t end)
{
    struct vm_struct *next = vma_next(vma);

    return next && next->start < end ? next : NULL;
}

#define for_each_vma(vma, mm) rb_for_each_entry (vma, &(mm)->vma_tree, node)

#define for_each_vma_safe(vma, next, mm)                                       \
    rb_for_each_entry_safe (vma, next, &(mm)->vma_tree, node)

#define for_each_vma_range(vma, mm, range)                                     \
    for ((vma) = vma_find_intersection((mm), (range)); (vma);                  \
         (vma) = vma_range_next((vma), (range).end))

#define for_each_vma_range_safe(vma, next, mm, range)                          \
    for ((vma) = vma_find_intersection((mm), (range));                         \
         (vma) && (((next) = vma_range_next((vma), (range).end)), 1);          \
         (vma) = (next))

int vma_insert(struct mm_struct *mm, struct vm_struct *vma);
void vma_remove(struct vm_struct *vma);

struct vm_struct *vma_map(struct mm_struct *mm, struct range range, unsigned long flags);
int vma_unmap(struct mm_struct *mm, struct range range);
int vma_move(struct mm_struct *mm, struct range old, struct range new);
int vma_protect(struct mm_struct *mm, struct range range, unsigned long flags);
void vma_link(struct vm_struct *vma);
void vma_unlink(struct vm_struct *vma);

int handle_page_fault(struct mm_struct *mm, vaddr_t addr, unsigned long access);

#endif /* _NUVIX_MM_H */
