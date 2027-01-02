#ifndef _NUVIX_ALLOC_H
#define _NUVIX_ALLOC_H

#include <nuvix/bitops.h>
#include <nuvix/cleanup.h>
#include <nuvix/ctypes.h>
#include <nuvix/page.h>

#define ALLOC_NOWAIT  ZERO
#define ALLOC_WAIT    BIT(0)
#define ALLOC_ZERO    BIT(1)

unsigned long managed_pages(void);
unsigned long buddy_pages(void);
unsigned long slab_pages(void);

struct page *alloc_pages(unsigned int order, unsigned long flags);

void free_pages(struct page *page);

static __always_inline struct page *alloc_page(unsigned long flags)
{
    return alloc_pages(0, flags);
}

DECLARE_FREE(page, struct page *, if (_T) free_pages(_T))

void *kmalloc(size_t size, unsigned long flags) __malloc __alloc_size(1);

size_t ksize(const void *ptr);

void kfree(const void *ptr);

DECLARE_FREE(kfree, void *, if (_T) kfree(_T))

#endif /* _NUVIX_ALLOC_H */
