#ifndef _NUVIX_ANON_H
#define _NUVIX_ANON_H

#include <nuvix/mm.h>

struct amapping {
    refcount_t refs;
    struct mutex lock;
    struct radix_tree pages;
    struct list_head vmas;
};

struct page *anon_lookup(struct mm_struct *mm, vaddr_t addr);

int anon_install(struct vm_struct *vma, vaddr_t addr, struct page *page);

int anon_clone(struct mm_struct *dst, struct mm_struct *src);

void anon_unmap(struct mm_struct *mm, struct range range);

int anon_move(struct mm_struct *mm, struct range old, struct range new);

struct amapping *amapping_alloc(void);

void amapping_get(struct amapping *map);

void amapping_put(struct amapping *map);

void amapping_link_locked(struct vm_struct *vma);

void amapping_unlink_locked(struct vm_struct *vma);

int amapping_fault(struct vm_struct *vma, vaddr_t addr);

#endif
