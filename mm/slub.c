#include <nuvix/assert.h>
#include <nuvix/bitops.h>
#include <nuvix/cpu.h>
#include <nuvix/irq.h>
#include <nuvix/macro.h>
#include <nuvix/module.h>
#include <nuvix/page.h>
#include <nuvix/sched.h>
#include <nuvix/alloc.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/vmstat.h>

#define KMALLOC_SHIFT_LOW  3
#define KMALLOC_SHIFT_HIGH 11
#define KMALLOC_MAX_SIZE   (1UL << KMALLOC_SHIFT_HIGH)
#define SLAB_POISON        0x6b

struct slub_pcpu {
    struct page *page;
    void *freelist;
} __aligned(SMP_CACHE_BYTES);

struct kmem_cache {
    unsigned int size;
    unsigned int objects;
    spinlock_t lock;
    struct list_head partial;
    unsigned long nr_pages;
    struct slub_pcpu pcpus[CONFIG_NR_CPUS];
};

static struct kmem_cache caches[KMALLOC_SHIFT_HIGH - KMALLOC_SHIFT_LOW + 1];

static_assert((1UL << KMALLOC_SHIFT_LOW) >= sizeof(void *),
              "smallest object must hold a free pointer");
static_assert(KMALLOC_MAX_SIZE <= PAGE_SIZE,
              "kmalloc caches must fit in a single page");

#ifdef CONFIG_DEBUG_ALLOC

static bool object_valid(struct page *page, const void *ptr)
{
    uintptr_t base = __va(page_to_phys(page));
    uintptr_t offset = (uintptr_t)ptr - base;
    struct kmem_cache *cache = page->slab.cache;

    return offset < cache->objects * cache->size && !(offset % cache->size);
}

static void check_free_object(struct page *page, void *ptr)
{
    struct kmem_cache *cache = page->slab.cache;
    unsigned char *bytes = ptr;

    Assert(object_valid(page, ptr), "invalid free object=%p", ptr);
    for (unsigned i = sizeof(void *); i < cache->size; ++i)
        Assert(bytes[i] == SLAB_POISON, "free object modified=%p offset=%u",
               ptr, i);
}

static struct slub_pcpu *find_frozen_pcpu(struct kmem_cache *cache,
                                          struct page *page)
{
    for (unsigned int cpu = 0; cpu < nr_cpus; ++cpu) {
        if (cache->pcpus[cpu].page == page)
            return &cache->pcpus[cpu];
    }
    return NULL;
}

static void check_free(struct page *page, void *ptr)
{
    struct kmem_cache *cache = page->slab.cache;
    void *next = page->slab.freelist;
    unsigned int nr_free = cache->objects - page->slab.inuse;
    struct slub_pcpu *local;
    unsigned int seen = 0;

    Assert(object_valid(page, ptr), "invalid object=%p", ptr);
    Assert(page->slab.inuse, "empty slab page=%p", (void *)page);
    for (unsigned int i = 0; i < nr_free; ++i) {
        Assert(next && object_valid(page, next), "corrupt freelist page=%p",
               (void *)page);
        Assert(next != ptr, "double free object=%p", ptr);
        next = *(void **)next;
    }
    Assert(!next, "corrupt freelist page=%p", (void *)page);
    if (!page->slab.frozen)
        return;

    local = find_frozen_pcpu(cache, page);
    Assert(local != NULL, "orphaned frozen slab page=%p", (void *)page);
    next = local->freelist;
    while (next) {
        Assert(seen < page->slab.inuse && object_valid(page, next),
               "corrupt pcpu freelist page=%p", (void *)page);
        Assert(next != ptr, "double free object=%p", ptr);
        next = *(void **)next;
        ++seen;
    }
}

#endif

static __noinline struct page *slab_alloc(struct kmem_cache *cache,
                                          unsigned long flags)
{
    struct page *page = alloc_page(flags);
    unsigned char *base;

    if (!page)
        return NULL;
    base = page_to_virt(page);
    page->type = PAGE_SLAB;
    page->slab.cache = cache;
    page->slab.freelist = base;
    page->slab.inuse = 0;
    page->slab.frozen = false;
    IFDEF(CONFIG_DEBUG_ALLOC, memset(base, SLAB_POISON, PAGE_SIZE));
    for (unsigned int i = 0; i < cache->objects; ++i) {
        void *object = base + i * cache->size;

        *(void **)object =
            i + 1 < cache->objects ? base + (i + 1) * cache->size : NULL;
    }
    return page;
}

static bool slab_free(struct kmem_cache *cache, struct page *page, void *ptr)
{
    bool full;

#ifdef CONFIG_DEBUG_ALLOC
    check_free(page, ptr);
    memset(ptr, SLAB_POISON, cache->size);
#endif

    *(void **)ptr = page->slab.freelist;
    page->slab.freelist = ptr;
    --page->slab.inuse;

    if (page->slab.frozen)
        return false;
    full = page->slab.inuse + 1 == cache->objects;
    if (page->slab.inuse) {
        if (full)
            list_add(&page->node, &cache->partial);
        return false;
    }
    if (!full)
        list_del(&page->node);
    --cache->nr_pages;
    return true;
}

static inline void *pcpu_pop(struct slub_pcpu *local)
{
    void *object = local->freelist;

    IFDEF(CONFIG_DEBUG_ALLOC, check_free_object(local->page, object));
    local->freelist = *(void **)object;
    return object;
}

static inline void pcpu_free(struct slub_pcpu *local, void *ptr)
{
#ifdef CONFIG_DEBUG_ALLOC
    check_free(local->page, ptr);
    memset(ptr, SLAB_POISON, local->page->slab.cache->size);
#endif
    *(void **)ptr = local->freelist;
    local->freelist = ptr;
}

static inline void pcpu_load(struct kmem_cache *cache, struct slub_pcpu *local,
                             struct page *page)
{
    local->page = page;
    local->freelist = page->slab.freelist;
    page->slab.freelist = NULL;
    page->slab.inuse = cache->objects;
    page->slab.frozen = true;
}

static bool pcpu_refill(struct kmem_cache *cache, struct slub_pcpu *local)
{
    struct page *page;

    if (local->page) {
        if (local->page->slab.freelist) {
            pcpu_load(cache, local, local->page);
            return true;
        }
        local->page->slab.frozen = false;
        local->page = NULL;
    }
    if (list_empty(&cache->partial))
        return false;
    page = list_first_entry(&cache->partial, struct page, node);
    list_del(&page->node);
    pcpu_load(cache, local, page);
    return true;
}

static void *cache_alloc(struct kmem_cache *cache, unsigned long mode)
{
    unsigned long flags = local_irq_save();
    struct slub_pcpu *local = &cache->pcpus[current_cpu_id()];
    struct page *page = NULL;
    void *object;

    if (likely(local->freelist)) {
        IFDEF(CONFIG_DEBUG_ALLOC, __spin_lock(&cache->lock));
        object = pcpu_pop(local);
        IFDEF(CONFIG_DEBUG_ALLOC, __spin_unlock(&cache->lock));
        local_irq_restore(flags);
        return object;
    }

    __spin_lock(&cache->lock);
    if (pcpu_refill(cache, local))
        goto pop;
    __spin_unlock(&cache->lock);
    local_irq_restore(flags);

    page = slab_alloc(cache, mode);
    if (!page)
        return NULL;

    flags = local_irq_save();
    local = &cache->pcpus[current_cpu_id()];
    __spin_lock(&cache->lock);
    if (local->freelist || pcpu_refill(cache, local))
        goto pop;
    ++cache->nr_pages;
    pcpu_load(cache, local, page);
    page = NULL;
pop:
    object = pcpu_pop(local);
    __spin_unlock(&cache->lock);
    local_irq_restore(flags);

    if (page) {
        page->type = PAGE_ALLOC;
        page->slab.cache = NULL;
        page->slab.freelist = NULL;
        free_pages(page);
    }
    return object;
}

static void cache_free(struct kmem_cache *cache, struct page *page, void *ptr)
{
    unsigned long flags = local_irq_save();
    struct slub_pcpu *local = &cache->pcpus[current_cpu_id()];
    bool empty;

    if (likely(page == local->page)) {
        IFDEF(CONFIG_DEBUG_ALLOC, __spin_lock(&cache->lock));
        pcpu_free(local, ptr);
        IFDEF(CONFIG_DEBUG_ALLOC, __spin_unlock(&cache->lock));
        local_irq_restore(flags);
        return;
    }

    __spin_lock(&cache->lock);
    empty = slab_free(cache, page, ptr);
    __spin_unlock(&cache->lock);
    local_irq_restore(flags);

    if (empty) {
        page->type = PAGE_ALLOC;
        page->slab.cache = NULL;
        page->slab.freelist = NULL;
        free_pages(page);
    }
}

void *kmalloc(size_t size, unsigned long flags)
{
    unsigned int index;
    unsigned int order;
    struct page *page;
    void *ptr;

    if (flags & ALLOC_WAIT)
        might_sleep();
    if (unlikely(!size))
        return NULL;
    if (likely(size <= KMALLOC_MAX_SIZE)) {
        if (size <= BIT(KMALLOC_SHIFT_LOW))
            index = 0;
        else
            index = fls((uint32_t)(size - 1)) - KMALLOC_SHIFT_LOW;
        ptr = cache_alloc(&caches[index], flags & ALLOC_WAIT);
    } else {
        order = flsl((size - 1) >> PAGE_SHIFT);
        page = alloc_pages(order, flags & ALLOC_WAIT);
        if (!page)
            return NULL;
        page->type = PAGE_KMALLOC;
        vmstat_add(VMSTAT_KMALLOC, 1L << order);
        ptr = page_to_virt(page);
    }
    if (ptr && (flags & ALLOC_ZERO))
        memset(ptr, 0, size);
    return ptr;
}

size_t ksize(const void *ptr)
{
    struct page *page;

    if (unlikely(!ptr))
        return 0;
    page = phys_to_page(__pa((uintptr_t)ptr));

#ifdef CONFIG_DEBUG_ALLOC
    Assert(page && (page->type == PAGE_SLAB || page->type == PAGE_KMALLOC),
           "invalid ksize object=%p\n", (void *)ptr);
#endif

    if (unlikely(page->type == PAGE_KMALLOC)) {
#ifdef CONFIG_DEBUG_ALLOC
        Assert((uintptr_t)ptr == __va(page_to_phys(page)),
               "invalid large ksize object=%p\n", (void *)ptr);
#endif
        return (size_t)PAGE_SIZE << page->order;
    }

    return page->slab.cache->size;
}

void kfree(const void *ptr)
{
    struct page *page;

    if (unlikely(!ptr))
        return;
    page = phys_to_page(__pa((uintptr_t)ptr));

#ifdef CONFIG_DEBUG_ALLOC
    Assert(page && (page->type == PAGE_SLAB || page->type == PAGE_KMALLOC),
           "invalid free object=%p\n", (void *)ptr);
#endif

    if (unlikely(page->type == PAGE_KMALLOC)) {
#ifdef CONFIG_DEBUG_ALLOC
        Assert((uintptr_t)ptr == __va(page_to_phys(page)),
               "invalid large free object=%p\n", (void *)ptr);
#endif
        vmstat_add(VMSTAT_KMALLOC, -(1L << page->order));
        page->type = PAGE_ALLOC;
        free_pages(page);
        return;
    }

    cache_free(page->slab.cache, page, (void *)ptr);
}

unsigned long slab_pages(void)
{
    unsigned long total = 0;

    for (int i = 0; i < ARRLEN(caches); ++i) {
        struct kmem_cache *cache = &caches[i];
        unsigned long flags;

        spin_lock_irqsave(&cache->lock, flags);
        total += cache->nr_pages;
        spin_unlock_irqrestore(&cache->lock, flags);
    }
    return total;
}

static int slub_init(void)
{
    for (int i = 0; i < ARRLEN(caches); ++i) {
        struct kmem_cache *cache = &caches[i];

        cache->size = 1U << (KMALLOC_SHIFT_LOW + i);
        cache->objects = PAGE_SIZE / cache->size;
        spin_lock_init(&cache->lock);
        INIT_LIST_HEAD(&cache->partial);
    }
    return 0;
}
EARLY_INIT(slub_init, EARLY_ORDER_SLUB);
