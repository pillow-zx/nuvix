#ifndef _NUVIX_PAGE_H
#define _NUVIX_PAGE_H

#include <nuvix/atomic.h>
#include <nuvix/ctypes.h>
#include <nuvix/layout.h>
#include <nuvix/list.h>
#include <nuvix/refcount.h>
#include <nuvix/cleanup.h>
#include <nuvix/string.h>

enum page_type {
    PAGE_TAIL = 0,
    PAGE_RESERVED,
    PAGE_BUDDY,
    PAGE_PERCPU,
    PAGE_ALLOC,
    PAGE_ANON,
    PAGE_PGTABLE,
    PAGE_SLAB,
    PAGE_KMALLOC,
};

#define PG_ICACHE_CLEAN (1U << 0)
#define PG_ORDER_NONE UINT8_MAX

struct kmem_cache;

struct page {
    uint8_t type;
    uint8_t order;
    atomic_t flags;
    refcount_t refcount;
    struct list_head node;
    union {
        struct {
            struct kmem_cache *cache;
            void *freelist;
            unsigned int inuse;
            bool frozen;
        } slab;
    };
} __aligned(64);

extern struct page *mem_map;
extern unsigned long min_pfn, max_pfn;

int page_init(void);

unsigned long managed_pages(void);

#ifdef CONFIG_PROC_FS
void buddy_meminfo(unsigned long *total, unsigned long *free);
void buddy_free_areas(unsigned long counts[CONFIG_MAX_ORDER]);
#endif

struct page *alloc_pages(int order);
void free_page(struct page *page);

static __always_inline struct page *alloc_page(void)
{
    return alloc_pages(0);
}

DECLARE_FREE(page, struct page *, if (_T) free_page(_T))

static __always_inline bool pfn_valid(unsigned long pfn)
{
    return likely(pfn >= min_pfn && pfn < max_pfn);
}

static __always_inline struct page *pfn_to_page(unsigned long pfn)
{
    if (!pfn_valid(pfn))
        return NULL;
    return mem_map + (pfn - min_pfn);
}

static __always_inline unsigned long page_to_pfn(const struct page *page)
{
    return min_pfn + (unsigned long)(page - mem_map);
}

static __always_inline struct page *phys_to_page(uint64_t paddr)
{
    return pfn_to_page(paddr >> PAGE_SHIFT);
}

static __always_inline uint64_t page_to_phys(const struct page *page)
{
    return (uint64_t)page_to_pfn(page) << PAGE_SHIFT;
}

static __always_inline void *page_to_virt(const struct page *page)
{
    return (void *)__va(page_to_phys(page));
}

static __always_inline struct page *alloc_zpage(void)
{
    struct page *page = alloc_page();

    if (page)
        memset(page_to_virt(page), 0, PAGE_SIZE);
    return page;
}

static __always_inline bool page_icache_clean(const struct page *page)
{
    return (atomic_read_acquire(&page->flags) & PG_ICACHE_CLEAN) != 0;
}

static __always_inline void page_icache_set(struct page *page)
{
    (void)atomic_fetch_or_release(PG_ICACHE_CLEAN, &page->flags);
}

static __always_inline void page_icache_clear(struct page *page)
{
    if (atomic_read(&page->flags) & PG_ICACHE_CLEAN)
        atomic_and(~PG_ICACHE_CLEAN, &page->flags);
}

#endif /* _NUVIX_PAGE_H */
