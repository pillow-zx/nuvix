#include <nuvix/anon.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/layout.h>
#include <nuvix/alloc.h>
#include <nuvix/errno.h>
#include <nuvix/assert.h>
#include <nuvix/page.h>
#include <nuvix/vfs.h>
#include <nuvix/math.h>

static inline struct mapping *vma_mapping(const struct vm_struct *vma)
{
    if (!vma->file || !vma->file->f_inode || vma->file->f_ops->mmap)
        return NULL;
    if (!vma->file->f_inode->i_mapping.m_ops)
        return NULL;
    return &vma->file->f_inode->i_mapping;
}

void vma_link(struct vm_struct *vma)
{
    struct mapping *m = vma_mapping(vma);

    if (vma->shanon) {
        mutex_lock(&vma->shanon->lock);
        amapping_link_locked(vma);
        mutex_unlock(&vma->shanon->lock);
        return;
    }
    if (!m)
        return;
    mutex_lock(&m->m_mmutex);
    list_add_tail(&vma->mnode, &m->m_vmas);
    mutex_unlock(&m->m_mmutex);
}

void vma_unlink(struct vm_struct *vma)
{
    struct mapping *m = vma_mapping(vma);
    struct range range = RANGE_INIT(vma->start, vma->end);

    if (vma->shanon)
        mutex_lock(&vma->shanon->lock);
    if (m)
        mutex_lock(&m->m_mmutex);
    pmap_unmap(&vma->mm->pmap, range);
    if (m) {
        list_del_init(&vma->mnode);
        mutex_unlock(&m->m_mmutex);
    }
    if (vma->shanon) {
        amapping_unlink_locked(vma);
        mutex_unlock(&vma->shanon->lock);
    } else if (!(vma->flags & VM_SHARED)) {
        anon_unmap(vma->mm, range);
    }
    vma_remove(vma);
}

struct vm_struct *vma_alloc(void)
{
    struct vm_struct *vma __free(kfree) =
        kmalloc(sizeof(*vma), ALLOC_WAIT | ALLOC_ZERO);

    if (!vma)
        return NULL;
    RB_CLEAR_NODE(&vma->node);
    INIT_LIST_HEAD(&vma->mnode);
    return move(vma);
}

void vma_copy(struct vm_struct *dst, const struct vm_struct *src)
{
    dst->start = src->start;
    dst->end = src->end;
    dst->flags = src->flags;
    dst->offset = src->offset;
    dst->file = fget(src->file);
    dst->shanon = src->shanon;
    if (dst->shanon)
        amapping_get(dst->shanon);
}

void vma_free(struct vm_struct *vma)
{
    Assert(!vma->mm && RB_EMPTY_NODE(&vma->node) && list_empty(&vma->mnode),
           "VMA free requires a detached VMA\n");
    if (vma->shanon)
        amapping_put(vma->shanon);
    fput(vma->file);
    kfree(vma);
}

struct vm_struct *vma_find(struct mm_struct *mm, vaddr_t addr)
{
    struct rb_node *node = mm->vma_tree.rb_node;

    while (node) {
        struct vm_struct *vma = rb_entry(node, struct vm_struct, node);

        if (addr < vma->start)
            node = node->rb_left;
        else if (addr >= vma->end)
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
        struct vm_struct *vma = rb_entry(node, struct vm_struct, node);

        if (range.start >= vma->end) {
            node = node->rb_right;
        } else {
            if (vma->start < range.end)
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

    Assert(!vma->mm && RB_EMPTY_NODE(&vma->node),
           "VMA insert requires a detached VMA\n");

    while (*link) {
        struct vm_struct *queued = rb_entry(*link, struct vm_struct, node);

        parent = *link;
        if (vma->end <= queued->start)
            link = &parent->rb_left;
        else if (vma->start >= queued->end)
            link = &parent->rb_right;
        else
            return -EEXIST;
    }
    vma->mm = mm;
    rb_link_node(&vma->node, parent, link);
    rb_insert_color(&vma->node, &mm->vma_tree);
    return 0;
}

void vma_remove(struct vm_struct *vma)
{
    Assert(vma->mm && !RB_EMPTY_NODE(&vma->node),
           "VMA remove requires a linked VMA\n");
    rb_erase(&vma->node, &vma->mm->vma_tree);
    RB_CLEAR_NODE(&vma->node);
    vma->mm = NULL;
}

struct vm_struct *vma_map(struct mm_struct *mm, struct range range,
                          unsigned long vm_flags)
{
    struct vm_struct *vma __free(vma) = vma_alloc();
    int ret;

    if (!vma)
        return ERR_PTR(-ENOMEM);
    vma->start = range.start;
    vma->end = range.end;
    vma->flags = vm_flags;
    ret = vma_insert(mm, vma);
    if (ret)
        return ERR_PTR(ret);
    return move(vma);
}

static void __vma_split(struct vm_struct *vma, vaddr_t addr,
                        struct vm_struct *right)
{
    struct mapping *m = vma_mapping(vma);
    int ret;

    vma_copy(right, vma);
    right->start = addr;
    if (right->file || right->shanon)
        right->offset += addr - vma->start;
    if (right->shanon)
        mutex_lock(&right->shanon->lock);
    if (m)
        mutex_lock(&m->m_mmutex);
    vma->end = addr;
    ret = vma_insert(vma->mm, right);
    Assert(!ret, "failed to insert split VMA\n");
    if (right->shanon) {
        amapping_link_locked(right);
        mutex_unlock(&right->shanon->lock);
    }
    if (m) {
        list_add_tail(&right->mnode, &m->m_vmas);
        mutex_unlock(&m->m_mmutex);
    }
}

static int vma_split(struct mm_struct *mm, struct range range)
{
    struct vm_struct *left __free(vma) = NULL;
    struct vm_struct *right __free(vma) = NULL;
    struct vm_struct *first = vma_find(mm, range.start);
    struct vm_struct *last = vma_find(mm, range.end - 1);

    if (first && first->start < range.start) {
        left = vma_alloc();
        if (!left)
            return -ENOMEM;
    }
    if (last && range.end < last->end) {
        right = vma_alloc();
        if (!right)
            return -ENOMEM;
    }
    if (left)
        __vma_split(first, range.start, move(left));
    if (right)
        __vma_split(vma_find(mm, range.end - 1), range.end, move(right));
    return 0;
}

int vma_unmap(struct mm_struct *mm, struct range range)
{
    struct vm_struct *pos, *next;
    int ret = vma_split(mm, range);

    if (ret)
        return ret;
    for_each_vma_range_safe (pos, next, mm, range) {
        struct vm_struct *vma __free(vma) = pos;

        vma_unlink(vma);
    }
    return 0;
}

int vma_move(struct mm_struct *mm, struct range old, struct range new)
{
    struct vm_struct *vma = vma_find(mm, old.start);
    struct vm_struct *left __free(vma) = NULL;
    struct vm_struct *right __free(vma) = NULL;
    int ret;

    if (vma->start < old.start) {
        left = vma_alloc();
        if (!left)
            return -ENOMEM;
    }
    if (old.end < vma->end) {
        right = vma_alloc();
        if (!right)
            return -ENOMEM;
    }
    ret = anon_move(mm, old, new);
    if (ret)
        return ret;
    if (left) {
        __vma_split(vma, old.start, move(left));
        vma = vma_find(mm, old.start);
    }
    if (right)
        __vma_split(vma, old.end, move(right));
    vma_remove(vma);
    vma->start = new.start;
    vma->end = new.end;
    ret = vma_insert(mm, vma);
    Assert(!ret, "failed to insert moved VMA\n");
    return 0;
}

int vma_protect(struct mm_struct *mm, struct range range,
                unsigned long vm_flags)
{
    vaddr_t addr = range.start;
    unsigned long prot = vm_flags & VM_ACCESS & ~VM_WRITE;
    struct vm_struct *vma;
    int ret = vma_split(mm, range);

    if (ret)
        return ret;
    for_each_vma_range (vma, mm, range) {
        struct mapping *m = vma_mapping(vma);

        if (vma->start != addr)
            return -ENOMEM;
        if ((vm_flags & VM_EXEC) && vma->file && vma->file->f_path.mnt &&
            (mnt_flags(vma->file->f_path.mnt) & MS_NOEXEC))
            return -EACCES;
        if ((vma->flags & VM_SHARED) && (vm_flags & VM_WRITE) && vma->file &&
            !FILE_WRITE(vma->file))
            return -EACCES;
        if (m)
            mutex_lock(&m->m_mmutex);
        vma->flags = (vma->flags & ~VM_ACCESS) | vm_flags;
        pmap_protect(&mm->pmap, RANGE_INIT(vma->start, vma->end), prot);
        if (m)
            mutex_unlock(&m->m_mmutex);
        addr = vma->end;
    }
    return addr == range.end ? 0 : -ENOMEM;
}
