#include <nuvix/assert.h>
#include <nuvix/atomic.h>
#include <nuvix/errno.h>
#include <nuvix/mapping.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/page.h>
#include <nuvix/printk.h>
#include <nuvix/alloc.h>
#include <nuvix/time.h>
#include <nuvix/wait.h>
#include <nuvix/workqueue.h>

struct mapping_cache {
    struct list_head dirty;
    struct list_head lru;
    struct mutex mutex;
    struct wait_queue wait;
    unsigned int nr_cache;
    unsigned int nr_dirty;
    uint64_t seq;
    size_t min_clean;
    size_t max_dirty;
    size_t limit;
};

static struct mapping_cache cache = {
    .dirty = LIST_INIT_HEAD(cache.dirty),
    .lru = LIST_INIT_HEAD(cache.lru),
    .mutex = MUTEX_INITIALIZER(cache.mutex),
    .wait = WAIT_QUEUE_INITIALIZER(cache.wait),
};

static void mapping_flusher(struct work *work);

static struct {
    DECLARE_MUTEX(wbmutex);
    struct workqueue *wq;
    DECLARE_WORK_TIMEOUT(work);
} mwbmanager = {
    .wbmutex = MUTEX_INITIALIZER(mwbmanager.wbmutex),
    .work = WORK_TIMEOUT_INITIALIZER(mwbmanager.work, mapping_flusher),
};

void mapping_init(struct mapping *m, const struct mapping_operations *ops,
                  struct mutex *mutex, unsigned int flags)
{
    m->m_ops = ops;
    m->mutex = mutex;
    radix_init(&m->pages);
    mutex_init(&m->map_lock);
    INIT_LIST_HEAD(&m->vmas);
    m->flags = flags;
    m->m_error = 0;
}

static void mapping_unmap(struct mapping *m, const struct cache_page *cp)
{
    uint64_t file_off = cp->index << PAGE_SHIFT;
    paddr_t paddr = page_to_phys(cp->page);
    struct vm_struct *vma;

    list_for_each_entry (vma, &m->vmas, mnode) {
        size_t len = vma->end - vma->start;
        paddr_t cur;
        vaddr_t va;

        if (file_off < vma->f_off || file_off - vma->f_off >= len)
            continue;
        va = vma->start + (file_off - vma->f_off);
        if (pmap_lookup(&vma->mm->pmap, va, &cur, NULL) && cur == paddr)
            pmap_unmap(&vma->mm->pmap, RANGE_INIT(va, va + PAGE_SIZE));
    }
}

static void mapping_mkclean(struct mapping *m, const struct cache_page *cp)
{
    uint64_t file_off = cp->index << PAGE_SHIFT;
    struct vm_struct *vma;

    list_for_each_entry (vma, &m->vmas, mnode) {
        size_t len = vma->end - vma->start;
        vaddr_t va;

        if (!(vma->flags & VM_SHARED) || !(vma->flags & VM_WRITE))
            continue;
        if (file_off < vma->f_off || file_off - vma->f_off >= len)
            continue;
        va = vma->start + (file_off - vma->f_off);
        pmap_protect(&vma->mm->pmap, RANGE_INIT(va, va + PAGE_SIZE),
                     vma->flags & PMAP_RO);
    }
}

static inline void mapping_assert_locked(struct mapping *m)
{
    if (m->mutex)
        assert_mutex_locked(m->mutex);
}

static inline void mapping_hold(struct mapping *m)
{
    if (m->m_ops->get)
        m->m_ops->get(m);
}

static inline void mapping_release(struct mapping *m)
{
    if (m->m_ops->put)
        m->m_ops->put(m);
}

static inline struct cache_page *mapping_find(struct mapping *m, uint64_t index)
{
    return radix_lookup(&m->pages, index);
}

static inline void cache_page_destroy(struct cache_page *cp)
{
    free_pages(cp->page);
    kfree(cp);
}

static inline bool mapping_unevictable(const struct mapping *m)
{
    return !!(m->flags & MAPPING_UNEVICTABLE);
}

static inline void mapping_link(struct cache_page *cp)
{
    if ((cp->state & CACHE_PAGE_DIRTY) || mapping_unevictable(cp->mapping))
        return;
    list_del_init(&cp->list);
    if ((cp->state & CACHE_PAGE_CACHED) && refcount_read(&cp->refs) == 1)
        list_add_tail(&cp->list, &cache.lru);
}

static void mapping_kick_flusher(void)
{
    workqueue_requeue_timeout(mwbmanager.wq, &mwbmanager.work, 0);
}

unsigned long mapping_reclaim(unsigned long target)
{
    LIST_HEAD(victims);
    struct cache_page *victim, *next;
    unsigned long reclaimed = 0;
    bool kick = false;

    if (!mutex_trylock(&cache.mutex))
        return 0;

    if (cache.nr_cache > cache.nr_dirty + cache.min_clean) {
        unsigned long leaves =
            cache.nr_cache - cache.nr_dirty - cache.min_clean;
        unsigned long limit = MIN_T(unsigned long, target, leaves);

        list_for_each_entry_safe (victim, next, &cache.lru, list) {
            struct mapping *m = victim->mapping;

            if (!mutex_trylock(&m->map_lock))
                continue;
            Assert(refcount_read(&victim->refs) == 1 &&
                       victim->state == CACHE_PAGE_CACHED,
                   "busy page on the mapping LRU\n");
            radix_remove(&m->pages, victim->index);
            victim->state &= ~CACHE_PAGE_CACHED;
            mapping_unmap(m, victim);
            mutex_unlock(&m->map_lock);
            list_move_tail(&victim->list, &victims);
            cache.nr_cache--;
            if (++reclaimed == limit)
                break;
        }
    }
    if (!reclaimed && cache.nr_dirty)
        kick = true;
    mutex_unlock(&cache.mutex);

    list_for_each_entry_safe (victim, next, &victims, list) {
        list_del(&victim->list);
        cache_page_destroy(victim);
    }
    if (kick)
        mapping_kick_flusher();
    return reclaimed;
}

static struct cache_page *mapping_lookup(struct mapping *m, uint64_t index,
                                         struct cache_page **missing)
{
    struct cache_page *cp;
    struct cache_page *cached;
    struct page *page;

    mutex_lock(&cache.mutex);
    cp = mapping_find(m, index);
    if (cp) {
        refcount_inc(&cp->refs);
        mapping_link(cp);
        mutex_unlock(&cache.mutex);
        return cp;
    }
    mutex_unlock(&cache.mutex);

    page = alloc_page(ALLOC_WAIT);
    if (!page)
        return ERR_PTR(-ENOMEM);
    cp = kmalloc(sizeof(*cp), ALLOC_WAIT | ALLOC_ZERO);
    if (!cp) {
        free_pages(page);
        return ERR_PTR(-ENOMEM);
    }
    cp->page = page;
    cp->mapping = m;
    cp->index = index;
    refcount_set(&cp->refs, 1);
    INIT_LIST_HEAD(&cp->list);
    mutex_init(&cp->mutex);
    mutex_lock(&cp->mutex);

    mutex_lock(&cache.mutex);
    cached = mapping_find(m, index);
    if (cached) {
        refcount_inc(&cached->refs);
        mapping_link(cached);
        mutex_unlock(&cache.mutex);
        mutex_unlock(&cp->mutex);
        cache_page_destroy(cp);
        return cached;
    }
    if (radix_insert(&m->pages, index, cp)) {
        mutex_unlock(&cache.mutex);
        mutex_unlock(&cp->mutex);
        cache_page_destroy(cp);
        return ERR_PTR(-ENOMEM);
    }
    cp->state = CACHE_PAGE_CACHED;
    refcount_inc(&cp->refs);
    if (!mapping_unevictable(m))
        cache.nr_cache++;
    mutex_unlock(&cache.mutex);

    *missing = cp;
    return NULL;
}

static struct cache_page *mapping_result(struct cache_page *cp)
{
    int ret = cp->error;

    mutex_unlock(&cp->mutex);
    if (!ret)
        return cp;
    mapping_put(cp);
    return ERR_PTR(ret);
}

struct cache_page *mapping_find_get(struct mapping *m, uint64_t index)
{
    struct cache_page *cp;

    might_sleep();
    mapping_assert_locked(m);
    mutex_lock(&cache.mutex);
    cp = mapping_find(m, index);
    if (cp) {
        refcount_inc(&cp->refs);
        mapping_link(cp);
    }
    mutex_unlock(&cache.mutex);
    if (!cp)
        return NULL;
    /* Wait for any concurrent read() on a newly inserted page to complete. */
    mutex_lock(&cp->mutex);
    return mapping_result(cp);
}

unsigned int mapping_find_range(struct mapping *m, struct range range,
                                struct cache_page **pages, unsigned int max)
{
    struct cache_page *cp;
    uint64_t idx;
    unsigned int nr = 0;
    unsigned int ready = 0;

    might_sleep();
    mapping_assert_locked(m);
    if (range_empty(range) || !max)
        return 0;

    mutex_lock(&cache.mutex);
    radix_for_each_range (&m->pages, idx, cp, range.start, range.end - 1) {
        refcount_inc(&cp->refs);
        mapping_link(cp);
        pages[nr++] = cp;
        if (nr == max)
            break;
    }
    mutex_unlock(&cache.mutex);

    for (unsigned int i = 0; i < nr; ++i) {
        cp = pages[i];
        if (!mutex_trylock(&cp->mutex)) {
            mapping_put(cp);
            continue;
        }
        if (cp->error) {
            mutex_unlock(&cp->mutex);
            mapping_put(cp);
            continue;
        }
        mutex_unlock(&cp->mutex);
        pages[ready++] = cp;
    }
    return ready;
}

bool mapping_get_ahead(struct mapping *m, uint64_t first, unsigned int nr,
                       unsigned int ahead, struct cache_page **pages)
{
    struct cache_page *missing[MAPPING_READ_MAX];
    unsigned int nr_missing = 0;
    unsigned int nr_primary;
    unsigned int missing_idx = 0;

    might_sleep();
    mapping_assert_locked(m);
    Assert(nr <= MAPPING_READ_MAX, "mapping read batch exceeds limit (%u)\n",
           nr);
    for (unsigned int i = 0; i < nr; ++i) {
        pages[i] = mapping_lookup(m, first + i, &missing[nr_missing]);
        if (!pages[i])
            ++nr_missing;
    }

    nr_primary = nr_missing;
    if (nr_primary && ahead) {
        unsigned int extra = MIN(ahead, MAPPING_READ_MAX - nr_missing);

        for (unsigned int i = 0; i < extra; ++i) {
            struct cache_page *cp;

            cp = mapping_lookup(m, first + nr + i, &missing[nr_missing]);
            if (!cp) {
                ++nr_missing;
            } else if (!IS_ERR(cp)) {
                mapping_put(cp);
            } else {
                break;
            }
        }
    }

    if (nr_missing)
        m->m_ops->read(missing, nr_missing);
    for (unsigned int i = 0; i < nr_missing; ++i) {
        struct cache_page *cp = missing[i];

        if (cp->error) {
            mutex_lock(&cache.mutex);
            radix_remove(&m->pages, cp->index);
            cp->state &= ~CACHE_PAGE_CACHED;
            if (!mapping_unevictable(m))
                cache.nr_cache--;
            refcount_dec(&cp->refs);
            mutex_unlock(&cache.mutex);
        }
        missing[i] = mapping_result(cp);
    }

    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];

        if (!cp) {
            pages[i] = missing[missing_idx++];
        } else if (!IS_ERR(cp)) {
            mutex_lock(&cp->mutex);
            pages[i] = mapping_result(cp);
        }
    }
    for (unsigned int i = nr_primary; i < nr_missing; ++i) {
        if (!IS_ERR(missing[i]))
            mapping_put(missing[i]);
    }
    return nr_primary != 0;
}

void mapping_get(struct mapping *m, uint64_t first, unsigned int nr,
                 struct cache_page **pages)
{
    mapping_get_ahead(m, first, nr, 0, pages);
}

static void mapping_notify(void)
{
    unsigned long flags;

    spin_lock_irqsave(&cache.wait.lock, flags);
    store_relaxed(&cache.seq, cache.seq + 1);
    wake_up_all_locked(&cache.wait);
    spin_unlock_irqrestore(&cache.wait.lock, flags);
}

void mapping_balance(const struct mapping *m)
{
    might_sleep();
    if (mapping_unevictable(m) || !m->m_ops || !m->m_ops->write)
        return;
    while (load_relaxed(&cache.nr_dirty) >= cache.limit) {
        uint64_t seq = load_relaxed(&cache.seq);

        mapping_kick_flusher();
        wait_event(&cache.wait, load_relaxed(&cache.nr_dirty) < cache.limit ||
                                    load_relaxed(&cache.seq) != seq);
    }
}

void mapping_dirty(struct cache_page *cp)
{
    struct mapping *m = cp->mapping;
    bool kick = false;

    mapping_assert_locked(m);
    assert_mutex_locked(&cp->mutex);
    page_icache_clear(cp->page);
    if (mapping_unevictable(m))
        return;
    Assert(m->m_ops->write, "dirty page without a write backend\n");
    mutex_lock(&cache.mutex);
    Assert(cp->state & CACHE_PAGE_CACHED, "dirtying a detached cache page\n");
    if (!(cp->state & CACHE_PAGE_DIRTY)) {
        mapping_hold(m);
        cp->state |= CACHE_PAGE_DIRTY;
        cache.nr_dirty++;
        list_move_tail(&cp->list, &cache.dirty);
        kick = cache.nr_dirty >= cache.max_dirty;
    }
    mutex_unlock(&cache.mutex);
    if (kick)
        mapping_kick_flusher();
}

void mapping_put(struct cache_page *cp)
{
    mutex_lock(&cache.mutex);
    if (refcount_dec_and_test(&cp->refs)) {
        Assert(!(cp->state & CACHE_PAGE_CACHED),
               "dropping the mapping cache reference with mapping_put\n");
        mutex_unlock(&cache.mutex);
        cache_page_destroy(cp);
        return;
    }
    mapping_link(cp);
    mutex_unlock(&cache.mutex);
}

static void mapping_sort(struct cache_page **pages, unsigned int nr)
{
    for (unsigned int i = 1; i < nr; ++i) {
        struct cache_page *cp = pages[i];
        unsigned int j = i;

        while (j && pages[j - 1]->index > cp->index) {
            pages[j] = pages[j - 1];
            --j;
        }
        pages[j] = cp;
    }
}

static int mapping_write(struct cache_page **pages, unsigned int nr)
{
    struct cache_page *dirty[MAPPING_WRITE_MAX];
    int errors[MAPPING_WRITE_MAX];
    struct mapping *m = pages[0]->mapping;
    unsigned int nr_dirty = 0;
    int ret = 0;

    Assert(nr && nr <= MAPPING_WRITE_MAX,
           "invalid mapping writeback batch (%u)\n", nr);

    mapping_sort(pages, nr);
    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];

        mutex_lock(&cp->mutex);
        mutex_lock(&cache.mutex);
        if (!(cp->state & CACHE_PAGE_DIRTY)) {
            mutex_unlock(&cache.mutex);
            mutex_unlock(&cp->mutex);
            continue;
        }
        mutex_lock(&m->map_lock);
        mapping_mkclean(m, cp);
        cp->state &= ~CACHE_PAGE_DIRTY;
        mutex_unlock(&m->map_lock);
        list_del_init(&cp->list);
        cache.nr_dirty--;
        mutex_unlock(&cache.mutex);
        dirty[nr_dirty++] = cp;
    }
    if (!nr_dirty)
        return 0;

    m->m_ops->write(dirty, nr_dirty, errors);

    mutex_lock(&cache.mutex);
    for (unsigned int i = 0; i < nr_dirty; ++i) {
        if (errors[i]) {
            m->m_error = errors[i];
            if (!ret)
                ret = errors[i];
        }
        mapping_link(dirty[i]);
    }
    mutex_unlock(&cache.mutex);
    for (unsigned int i = 0; i < nr_dirty; ++i) {
        mutex_unlock(&dirty[i]->mutex);
        mapping_release(m);
    }
    mapping_notify();
    return ret;
}

static unsigned int mapping_collect(struct mapping *m,
                                    struct cache_page **pages,
                                    unsigned int limit)
{
    struct cache_page *cp;
    unsigned int nr = 0;

    mutex_lock(&cache.mutex);
    list_for_each_entry (cp, &cache.dirty, list) {
        if (m && cp->mapping != m)
            continue;
        mapping_hold(cp->mapping);
        refcount_inc(&cp->refs);
        pages[nr++] = cp;
        if (nr == limit)
            break;
    }
    mutex_unlock(&cache.mutex);
    return nr;
}

int mapping_flush(struct mapping *m)
{
    struct cache_page *pages[MAPPING_WRITE_MAX];
    unsigned int remaining;
    int ret;

    might_sleep();
    mapping_assert_locked(m);
    mutex_lock(&cache.mutex);
    remaining = cache.nr_dirty;
    ret = m->m_error;
    mutex_unlock(&cache.mutex);
    while (remaining) {
        unsigned int nr = mapping_collect(
            m, pages, MIN_T(unsigned int, remaining, ARRLEN(pages)));
        int err;

        if (!nr)
            break;
        remaining -= nr;
        err = mapping_write(pages, nr);
        if (err && !ret)
            ret = err;
        for (unsigned int i = 0; i < nr; ++i) {
            mapping_put(pages[i]);
            mapping_release(m);
        }
    }
    if (!ret) {
        mutex_lock(&cache.mutex);
        ret = m->m_error;
        mutex_unlock(&cache.mutex);
    }
    return ret;
}

size_t mapping_purge(struct mapping *m, uint64_t start, uint64_t end)
{
    size_t purged = 0;
    bool purged_dirty = false;
    uint64_t cur = start;
    uint64_t max;

    mapping_assert_locked(m);
    if (start >= end)
        return 0;
    max = end - 1;
    for (;;) {
        struct cache_page *victim;
        bool dirty = false;

        mutex_lock(&cache.mutex);
        victim = radix_find(&m->pages, &cur, max);
        if (victim)
            refcount_inc(&victim->refs);
        mutex_unlock(&cache.mutex);
        if (!victim)
            break;

        mutex_lock(&victim->mutex);
        mutex_lock(&cache.mutex);
        if (victim->state & CACHE_PAGE_CACHED) {
            dirty = victim->state & CACHE_PAGE_DIRTY;
            if (dirty)
                cache.nr_dirty--;
            radix_remove(&m->pages, victim->index);
            list_del_init(&victim->list);
            mutex_lock(&m->map_lock);
            victim->state = 0;
            mapping_unmap(m, victim);
            mutex_unlock(&m->map_lock);
            if (!mapping_unevictable(m))
                cache.nr_cache--;
            refcount_dec(&victim->refs);
            purged++;
        }
        mutex_unlock(&cache.mutex);
        mutex_unlock(&victim->mutex);
        mapping_put(victim);
        if (dirty) {
            purged_dirty = true;
            mapping_release(m);
        }
        if (cur >= max)
            break;
        cur++;
    }
    if (purged_dirty)
        mapping_notify();
    return purged;
}

void mapping_reset(struct mapping *m)
{
    mapping_purge(m, 0, UINT64_MAX);
    mutex_lock(&cache.mutex);
    m->m_error = 0;
    mutex_unlock(&cache.mutex);
}

static void mapping_write_all(void)
{
    struct cache_page *pages[MAPPING_WRITE_MAX];
    unsigned int remaining;

    assert_mutex_locked(&mwbmanager.wbmutex);
    mutex_lock(&cache.mutex);
    remaining = cache.nr_dirty;
    mutex_unlock(&cache.mutex);
    while (remaining) {
        unsigned int nr = mapping_collect(
            NULL, pages, MIN_T(unsigned int, remaining, ARRLEN(pages)));

        if (!nr)
            break;
        remaining -= nr;
        for (unsigned int i = 0; i < nr; i++) {
            struct cache_page *cp = pages[i];
            struct mapping *m = cp->mapping;
            int ret;

            if (m->mutex)
                mutex_lock(m->mutex);
            ret = mapping_write(&cp, 1);
            if (m->mutex)
                mutex_unlock(m->mutex);
            if (ret)
                pr_warn("mapping writeback failed (%d)\n", ret);
            mapping_put(cp);
            mapping_release(m);
        }
    }
    mapping_notify();
}

void mapping_wblock(void)
{
    mutex_lock(&mwbmanager.wbmutex);
}

void mapping_wbunlock(void)
{
    mutex_unlock(&mwbmanager.wbmutex);
}

void mapping_sync(void)
{
    mapping_write_all();
    /* Inode eviction during the first pass can dirty metadata. */
    mapping_write_all();
}

static void mapping_flusher(struct work *work)
{
    uint64_t period = time_ticks_from_ms(30 * MSEC_PER_SEC);

    (void)work;
    mutex_lock(&mwbmanager.wbmutex);
    mapping_write_all();
    mutex_unlock(&mwbmanager.wbmutex);
    workqueue_enqueue_timeout(mwbmanager.wq, &mwbmanager.work, period);
}

static int mapping_cache_init(void)
{
    cache.min_clean = CLAMP(managed_pages() / 16, 64UL, 512UL);
    cache.max_dirty = MAX(managed_pages() / 8, 16UL);
    cache.limit = cache.max_dirty * 2;

    mwbmanager.wq = workqueue_create("writeback", 1);
    if (!mwbmanager.wq)
        return -ENOMEM;
    workqueue_enqueue_timeout(mwbmanager.wq, &mwbmanager.work,
                              time_ticks_from_ms(30 * MSEC_PER_SEC));
    return 0;
}
MODULE_INIT(mapping_cache_init, 100);
