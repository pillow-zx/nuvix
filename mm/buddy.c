#define pr_fmt(fmt) "buddy: " fmt

#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/bitops.h>
#include <nuvix/cpu.h>
#include <nuvix/errno.h>
#include <nuvix/irq.h>
#include <nuvix/mapping.h>
#include <nuvix/math.h>
#include <nuvix/memblock.h>
#include <nuvix/module.h>
#include <nuvix/page.h>
#include <nuvix/printk.h>
#include <nuvix/procfs.h>
#include <nuvix/range.h>
#include <nuvix/sched.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/vmstat.h>

#define PCPU_HIGH            32U
#define PCPU_BATCH           8U
#define RECLAIM_BATCH_SINGLE 8UL
#define RECLAIM_BATCH_ORDER  16UL
#define RECLAIM_ORDER_TRIES  4U

struct buddy_pcpu {
    struct list_head list;
    unsigned int count;
} __aligned(SMP_CACHE_BYTES);

static struct free_area {
    struct list_head list;
    unsigned long nr_free;
} free_area[CONFIG_MAX_ORDER];

static DEFINE_SPINLOCK(buddy_lock);
static struct buddy_pcpu pcpus[CONFIG_NR_CPUS];
static unsigned long free_mask;
static unsigned long nr_managed;

static_assert(CONFIG_MAX_ORDER <= BITS_PER_LONG,
              "free_mask must cover all buddy orders");

static void buddy_add(struct page *page, unsigned int order)
{
    page->type = PAGE_BUDDY;
    page->order = order;
    list_add(&page->node, &free_area[order].list);
    ++free_area[order].nr_free;
    BIT_SET(free_mask, order);
}

static void buddy_del(struct page *page)
{
    if (!--free_area[page->order].nr_free)
        BIT_CLEAR(free_mask, page->order);
    list_del(&page->node);
    page->type = PAGE_TAIL;
    page->order = PG_ORDER_NONE;
}

static void buddy_merge(unsigned long pfn, unsigned int order)
{
    while (order + 1 < CONFIG_MAX_ORDER) {
        unsigned long buddy_pfn = pfn ^ (1UL << order);
        struct page *buddy = pfn_to_page(buddy_pfn);

        if (!buddy || buddy->type != PAGE_BUDDY || buddy->order != order)
            break;
        buddy_del(buddy);
        pfn = MIN(pfn, buddy_pfn);
        ++order;
    }
    buddy_add(pfn_to_page(pfn), order);
}

static struct page *buddy_alloc(unsigned int order)
{
    unsigned long avail = free_mask & (~0UL << order);
    unsigned int index;
    struct page *page;

    if (!avail)
        return NULL;
    index = (unsigned int)__ffs(avail);
    page = list_first_entry(&free_area[index].list, struct page, node);
    buddy_del(page);
    while (index > order) {
        --index;
        buddy_add(page + BIT(index), index);
    }
    return page;
}

static inline void pcpu_push(struct buddy_pcpu *local, struct page *page)
{
    page->type = PAGE_PERCPU;
    list_add(&page->node, &local->list);
    store_relaxed(&local->count, local->count + 1);
}

static inline struct page *pcpu_pop(struct buddy_pcpu *local)
{
    struct page *page = list_first_entry(&local->list, struct page, node);

    list_del(&page->node);
    store_relaxed(&local->count, local->count - 1);
    return page;
}

static void pcpu_drain(struct buddy_pcpu *local, unsigned int count)
{
    for (unsigned int i = 0; i < count; ++i) {
        struct page *page = list_entry(local->list.prev, struct page, node);

        list_del(&page->node);
        page->type = PAGE_TAIL;
        buddy_merge(page_to_pfn(page), 0);
    }
    store_relaxed(&local->count, local->count - count);
}

static struct page *pcpu_refill(struct buddy_pcpu *local)
{
    struct page *page = buddy_alloc(0);
    struct page *p;
    unsigned int added = 0;

    if (!page)
        return NULL;
    while (added + 1 < PCPU_BATCH && (p = buddy_alloc(0)) != NULL) {
        p->type = PAGE_PERCPU;
        list_add(&p->node, &local->list);
        ++added;
    }
    store_relaxed(&local->count, added);
    return page;
}

static struct page *pcpu_alloc(void)
{
    unsigned long flags = local_irq_save();
    struct buddy_pcpu *local = &pcpus[current_cpu_id()];
    struct page *page;

    if (likely(!list_empty(&local->list))) {
        page = pcpu_pop(local);
    } else {
        __spin_lock(&buddy_lock);
        page = pcpu_refill(local);
        __spin_unlock(&buddy_lock);
    }
    local_irq_restore(flags);
    return page;
}

static void pcpu_free(struct page *page)
{
    unsigned long flags = local_irq_save();
    struct buddy_pcpu *local = &pcpus[current_cpu_id()];

    pcpu_push(local, page);
    if (local->count > PCPU_HIGH) {
        __spin_lock(&buddy_lock);
        pcpu_drain(local, PCPU_BATCH);
        __spin_unlock(&buddy_lock);
    }
    local_irq_restore(flags);
}

static struct page *buddy_tryalloc(unsigned int order)
{
    struct buddy_pcpu *local;
    struct page *page;
    unsigned long flags;

    if (order == 0)
        return pcpu_alloc();

    spin_lock_irqsave(&buddy_lock, flags);
    page = buddy_alloc(order);
    local = &pcpus[current_cpu_id()];
    if (!page && local->count) {
        pcpu_drain(local, local->count);
        page = buddy_alloc(order);
    }
    spin_unlock_irqrestore(&buddy_lock, flags);
    return page;
}

static __noinline struct page *buddy_reclaim_alloc(unsigned int order)
{
    unsigned int tries = order ? RECLAIM_ORDER_TRIES : 1U;
    unsigned long batch =
        order ? MAX(BIT(order), RECLAIM_BATCH_ORDER) : RECLAIM_BATCH_SINGLE;

    for (unsigned int i = 0; i < tries; ++i) {
        struct page *page;

        if (!mapping_reclaim(batch))
            break;
        page = buddy_tryalloc(order);
        if (page)
            return page;
    }
    return NULL;
}

struct page *alloc_pages(unsigned int order, unsigned long flags)
{
    struct page *page;

    if (flags & ALLOC_WAIT)
        might_sleep();
    if (unlikely(order >= CONFIG_MAX_ORDER))
        return NULL;

    page = buddy_tryalloc(order);
    if (unlikely(!page)) {
        if (!(flags & ALLOC_WAIT))
            return NULL;
        page = buddy_reclaim_alloc(order);
        if (!page)
            return NULL;
    }
    page->type = PAGE_ALLOC;
    page->order = (uint8_t)order;
    refcount_set(&page->refcount, 1);
    if (flags & ALLOC_ZERO)
        memset(page_to_virt(page), 0, (size_t)PAGE_SIZE << order);
    return page;
}

#ifdef CONFIG_DEBUG_ALLOC
static bool allocated_block(const struct page *page)
{
    uintptr_t addr = (uintptr_t)page;
    uintptr_t start = (uintptr_t)mem_map;
    unsigned long pfn, nr;

    if (addr < start || addr >= (uintptr_t)(mem_map + (max_pfn - min_pfn)) ||
        (addr - start) % sizeof(*page))
        return false;
    if (page->order >= CONFIG_MAX_ORDER ||
        (page->type != PAGE_ALLOC && page->type != PAGE_PRIVANON &&
         page->type != PAGE_SHANON) ||
        !refcount_read(&page->refcount))
        return false;

    pfn = page_to_pfn(page);
    nr = 1UL << page->order;
    return !(pfn & (nr - 1)) && nr <= max_pfn - pfn;
}
#endif

void free_pages(struct page *page)
{
    unsigned long flags;
    unsigned int order;

    if (!page)
        return;

#ifdef CONFIG_DEBUG_ALLOC
    Assert(allocated_block(page), "invalid free page=%p\n", (void *)page);
#endif

    if (!refcount_dec_and_test(&page->refcount))
        return;

    order = page->order;

#ifdef CONFIG_DEBUG_ALLOC
    for (unsigned long i = 1; i < (1UL << order); ++i)
        Assert(page[i].type == PAGE_TAIL && !atomic_read(&page[i].flags) &&
                   page[i].order == PG_ORDER_NONE &&
                   !refcount_read(&page[i].refcount),
               "invalid interior page=%p\n", (void *)&page[i]);
#endif

    atomic_set(&page->flags, 0);
    page->order = PG_ORDER_NONE;
    if (order == 0) {
        if (page->type == PAGE_PRIVANON)
            vmstat_dec(VMSTAT_PRIVANON);
        else if (page->type == PAGE_SHANON)
            vmstat_dec(VMSTAT_SHANON);
        pcpu_free(page);
        return;
    }

    page->type = PAGE_TAIL;
    spin_lock_irqsave(&buddy_lock, flags);
    buddy_merge(page_to_pfn(page), order);
    spin_unlock_irqrestore(&buddy_lock, flags);
}

static unsigned long buddy_snapshot(unsigned long *counts)
{
    unsigned long total = 0;
    unsigned long flags;

    spin_lock_irqsave(&buddy_lock, flags);
    for (unsigned int order = 0; order < CONFIG_MAX_ORDER; ++order) {
        unsigned long blocks = free_area[order].nr_free;

        if (counts)
            counts[order] = blocks;
        total += blocks << order;
    }
    spin_unlock_irqrestore(&buddy_lock, flags);
    return total;
}

unsigned long managed_pages(void)
{
    return nr_managed;
}

unsigned long buddy_pages(void)
{
    unsigned long free = 0;

    for (unsigned int cpu = 0; cpu < nr_cpus; ++cpu)
        free += load_relaxed(&pcpus[cpu].count);
    return free + buddy_snapshot(NULL);
}

#ifdef CONFIG_PROC_FS
static int meminfo_show(struct procfs_buf *buf, void *data)
{
    unsigned long total = vmstat_read(VMSTAT_MANAGED);
    unsigned long free = vmstat_read(VMSTAT_FREE);

    (void)data;
#define INFO(x) ((unsigned long long)(x) * (PAGE_SIZE / 1024))
    procfs_printf(buf, "MemTotal:     %llu kB\n", INFO(total));
    procfs_printf(buf, "MemFree:      %llu kB\n", INFO(free));
    procfs_printf(buf, "MemAvailable: %llu kB\n", INFO(free));
    procfs_printf(buf, "Slab:         %llu kB\n", INFO(vmstat_read(VMSTAT_SLAB)));
#undef INFO
    return 0;
}

static int buddyinfo_show(struct procfs_buf *buf, void *data)
{
    unsigned long counts[CONFIG_MAX_ORDER];

    (void)data;
    buddy_snapshot(counts);
    procfs_puts(buf, "Node 0, zone   Normal");
    for (unsigned int order = 0; order < CONFIG_MAX_ORDER; ++order)
        procfs_printf(buf, " %lu", counts[order]);
    procfs_putc(buf, '\n');
    return 0;
}

PROCFS_FILE("meminfo", 0444, meminfo_show);
PROCFS_FILE("buddyinfo", 0444, buddyinfo_show);
#endif

static void buddy_release(struct range r)
{
    if (range_empty(r))
        return;

    for (unsigned long pfn = r.start; pfn < r.end; ++pfn)
        pfn_to_page(pfn)->type = PAGE_TAIL;
    nr_managed += range_len(r);

    while (r.start < r.end) {
        unsigned int order = MIN(ctz64(r.start), ilog2(r.end - r.start));

        order = MIN(order, (unsigned int)(CONFIG_MAX_ORDER - 1));
        buddy_add(pfn_to_page(r.start), order);
        r.start += BIT(order);
    }
}

static void buddy_dump(void)
{
    unsigned long counts[CONFIG_MAX_ORDER];
    unsigned long total = buddy_snapshot(counts);

    pr_info("managed=%lu reserved=%lu free=%lu pages\n", nr_managed,
            max_pfn - min_pfn - nr_managed, total);
    for (unsigned int order = 0; order < CONFIG_MAX_ORDER; ++order)
        pr_info("order=%u blocks=%lu pages=%lu\n", order, counts[order],
                counts[order] << order);
}

static int buddy_init(void)
{
    unsigned long start = min_pfn;

    for (unsigned int order = 0; order < CONFIG_MAX_ORDER; ++order)
        INIT_LIST_HEAD(&free_area[order].list);
    for (unsigned int cpu = 0; cpu < CONFIG_NR_CPUS; ++cpu)
        INIT_LIST_HEAD(&pcpus[cpu].list);

    /* Reservations are sorted by base but can overlap and be unaligned. */
    for (unsigned int i = 0; i < memblock.nr_reserved; ++i) {
        const struct memblock_region *region = &memblock.reserved[i];
        paddr_t end = region->base + region->size;
        unsigned long first = region->base >> PAGE_SHIFT;
        unsigned long last = (end >> PAGE_SHIFT) + !!(end & (PAGE_SIZE - 1));

        if (last <= start)
            continue;
        if (first >= max_pfn)
            break;
        buddy_release(RANGE_INIT(start, first));
        start = MIN(last, max_pfn);
    }
    buddy_release(RANGE_INIT(start, max_pfn));

    buddy_dump();
    return 0;
}
EARLY_INIT(buddy_init, EARLY_ORDER_BUDDY);
