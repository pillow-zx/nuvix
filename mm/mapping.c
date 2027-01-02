#include <nuvix/assert.h>
#include <nuvix/atomic.h>
#include <nuvix/errno.h>
#include <nuvix/hashtable.h>
#include <nuvix/mapping.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/page.h>
#include <nuvix/printk.h>
#include <nuvix/alloc.h>
#include <nuvix/time.h>
#include <nuvix/vmstat.h>
#include <nuvix/wait.h>
#include <nuvix/workqueue.h>

#define MAPPING_TAG_DIRTY     RADIX_TAG_0
#define MAPPING_TAG_WRITEBACK RADIX_TAG_1
#define MAPPING_LRU_BITS      4
#define MAPPING_LRUS          (1U << MAPPING_LRU_BITS)

struct mapping_lru {
    struct mutex lock;
    struct list_head pages;
    unsigned long nr_pages;
} __aligned(64);

struct mapping_cache {
    struct mapping_lru lrus[MAPPING_LRUS];
    atomic_t cursor;
    struct list_head mappings;
    DECLARE_MUTEX(mutex);
    DECLARE_WAIT_QUEUE(wait);
    atomic64_t nr_clean;
    atomic64_t nr_dirty;
    uint64_t seq;
    int64_t min_clean;
    int64_t max_dirty;
    int64_t limit;
};

static struct mapping_cache cache = {
    .mappings = LIST_INIT_HEAD(cache.mappings),
    .mutex = MUTEX_INITIALIZER(cache.mutex),
    .wait = WAIT_QUEUE_INITIALIZER(cache.wait),
};

static void mapping_flusher(struct work *work);

static struct {
    struct workqueue *wq;
    DECLARE_MUTEX(wbmutex);
    DECLARE_WORK_TIMEOUT(work);
} mwbmanager = {
    .wbmutex = MUTEX_INITIALIZER(mwbmanager.wbmutex),
    .work = WORK_TIMEOUT_INITIALIZER(mwbmanager.work, mapping_flusher),
};

void mapping_init(struct mapping *m, const struct mapping_operations *ops,
                  struct mutex *mutex, unsigned int flags)
{
    m->m_ops = ops;
    m->m_mutex = mutex;
    mutex_init(&m->m_cmutex);
    radix_init(&m->m_pages);
    m->m_nr_pages = 0;
    m->m_nr_dirty = 0;
    m->m_index = 0;
    INIT_LIST_HEAD(&m->m_dirty);
    mutex_init(&m->m_mmutex);
    INIT_LIST_HEAD(&m->m_vmas);
    m->m_flags = flags;
    m->m_error = 0;
}

static void mapping_unmap(struct mapping *m, const struct cache_page *cp)
{
    uint64_t file_off = cp->index << PAGE_SHIFT;
    paddr_t paddr = page_to_phys(cp->page);
    struct vm_struct *vma;

    list_for_each_entry (vma, &m->m_vmas, mnode) {
        size_t len = vma->end - vma->start;
        paddr_t cur;
        vaddr_t va;

        if (file_off < vma->offset || file_off - vma->offset >= len)
            continue;
        va = vma->start + (file_off - vma->offset);
        if (pmap_lookup(&vma->mm->pmap, va, &cur, NULL) && cur == paddr)
            pmap_unmap(&vma->mm->pmap, RANGE_INIT(va, va + PAGE_SIZE));
    }
}

static void mapping_mkclean(struct mapping *m, const struct cache_page *cp)
{
    uint64_t file_off = cp->index << PAGE_SHIFT;
    struct vm_struct *vma;

    list_for_each_entry (vma, &m->m_vmas, mnode) {
        size_t len = vma->end - vma->start;
        vaddr_t va;

        if (!(vma->flags & VM_SHARED) || !(vma->flags & VM_WRITE))
            continue;
        if (file_off < vma->offset || file_off - vma->offset >= len)
            continue;
        va = vma->start + (file_off - vma->offset);
        pmap_wrprotect(&vma->mm->pmap, RANGE_INIT(va, va + PAGE_SIZE));
    }
}

static inline void mapping_assert_locked(struct mapping *m)
{
    if (m->m_mutex)
        assert_mutex_locked(m->m_mutex);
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

static struct cache_page *mapping_lookup_locked(struct mapping *m,
                                                uint64_t index, bool demand)
{
    struct cache_page *cp = radix_lookup(&m->m_pages, index);

    if (cp) {
        refcount_inc(&cp->refs);
        if (demand)
            cp->state |= CACHE_PAGE_REFERENCED;
    }
    return cp;
}

static void mapping_remove_page(struct mapping *m, struct cache_page *cp)
{
    radix_remove(&m->m_pages, cp->index);
    store_relaxed(&m->m_nr_pages, m->m_nr_pages - 1);
    vmstat_dec(VMSTAT_CACHE);
}

static inline void cache_page_destroy(struct cache_page *cp)
{
    free_pages(cp->page);
    kfree(cp);
}

static struct mapping_lru *mapping_lru(const struct mapping *m)
{
    return &cache.lrus[hash_64((uintptr_t)m, MAPPING_LRU_BITS)];
}

static void mapping_lru_add(struct mapping *m, struct cache_page **pages,
                            unsigned int nr)
{
    struct mapping_lru *lru = mapping_lru(m);

    mutex_lock(&lru->lock);
    for (unsigned int i = 0; i < nr; ++i)
        list_add_tail(&pages[i]->lru, &lru->pages);
    lru->nr_pages += nr;
    atomic64_add(nr, &cache.nr_clean);
    mutex_unlock(&lru->lock);
}

static void mapping_lru_del(struct cache_page *cp)
{
    struct mapping_lru *lru = mapping_lru(cp->mapping);

    mutex_lock(&lru->lock);
    list_del_init(&cp->lru);
    lru->nr_pages--;
    atomic64_dec(&cache.nr_clean);
    mutex_unlock(&lru->lock);
}

unsigned long mapping_clean_pages(void)
{
    return atomic64_read(&cache.nr_clean);
}

unsigned long mapping_dirty_pages(void)
{
    return atomic64_read(&cache.nr_dirty);
}

unsigned long mapping_reclaimable_pages(void)
{
    int64_t clean = atomic64_read(&cache.nr_clean);

    return clean > cache.min_clean ? clean - cache.min_clean : 0;
}

static void mapping_kick_flusher(void)
{
    workqueue_requeue_timeout(mwbmanager.wq, &mwbmanager.work, 0);
}

static bool mapping_reserve_clean(void)
{
    int64_t clean = atomic64_read(&cache.nr_clean);

    while (clean > cache.min_clean) {
        if (atomic64_try_cmpxchg_relaxed(&cache.nr_clean, &clean, clean - 1))
            return true;
    }
    return false;
}

static unsigned long mapping_scan(struct mapping_lru *lru, unsigned long target)
{
    unsigned long reclaimed = 0;
    unsigned long budget;

    if (!mutex_trylock(&lru->lock))
        return 0;
    budget = lru->nr_pages;
    while (budget-- && !list_empty(&lru->pages)) {
        struct cache_page *cp =
            list_first_entry(&lru->pages, struct cache_page, lru);
        struct mapping *m = cp->mapping;

        if (!mutex_trylock(&m->m_cmutex))
            goto rotate;
        if (refcount_read(&cp->refs) != 1)
            goto skip;
        if (cp->state & CACHE_PAGE_REFERENCED) {
            cp->state &= ~CACHE_PAGE_REFERENCED;
            goto skip;
        }
        if (!mutex_trylock(&m->m_mmutex))
            goto skip;
        if (!mapping_reserve_clean()) {
            mutex_unlock(&m->m_mmutex);
            mutex_unlock(&m->m_cmutex);
            break;
        }
        list_del(&cp->lru);
        lru->nr_pages--;
        mutex_unlock(&lru->lock);

        mapping_remove_page(m, cp);
        cp->state = 0;
        mapping_unmap(m, cp);
        mutex_unlock(&m->m_mmutex);
        mutex_unlock(&m->m_cmutex);
        mapping_put(cp);
        if (++reclaimed == target || !mutex_trylock(&lru->lock))
            return reclaimed;
        continue;
    skip:
        mutex_unlock(&m->m_cmutex);
    rotate:
        list_move_tail(&cp->lru, &lru->pages);
    }
    mutex_unlock(&lru->lock);
    return reclaimed;
}

unsigned long mapping_reclaim(unsigned long target)
{
    unsigned int start = atomic_fetch_add_relaxed(1, &cache.cursor);
    unsigned long reclaimed = 0;

    for (unsigned int i = 0; i < 2 * MAPPING_LRUS && reclaimed < target; ++i) {
        unsigned int slot = (start + i) % MAPPING_LRUS;

        if (atomic64_read(&cache.nr_clean) <= cache.min_clean)
            break;
        reclaimed += mapping_scan(&cache.lrus[slot], target - reclaimed);
    }
    if (!reclaimed && atomic64_read(&cache.nr_dirty))
        mapping_kick_flusher();
    return reclaimed;
}

static struct cache_page *mapping_lookup(struct mapping *m, uint64_t index,
                                         struct cache_page **missing,
                                         bool demand)
{
    struct cache_page *cp;
    struct cache_page *cached;
    struct page *page;
    int ret;

    mutex_lock(&m->m_cmutex);
    cp = mapping_lookup_locked(m, index, demand);
    mutex_unlock(&m->m_cmutex);
    if (cp)
        return cp;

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
    INIT_LIST_HEAD(&cp->lru);
    mutex_init(&cp->mutex);
    mutex_lock(&cp->mutex);

    mutex_lock(&m->m_cmutex);
    cached = mapping_lookup_locked(m, index, demand);
    if (cached) {
        mutex_unlock(&m->m_cmutex);
        mutex_unlock(&cp->mutex);
        cache_page_destroy(cp);
        return cached;
    }
    ret = radix_insert_nowait(&m->m_pages, index, cp);
    if (ret) {
        mutex_unlock(&m->m_cmutex);
        mutex_unlock(&cp->mutex);
        cache_page_destroy(cp);
        return ERR_PTR(ret);
    }
    store_relaxed(&m->m_nr_pages, m->m_nr_pages + 1);
    vmstat_inc(VMSTAT_CACHE);
    cp->state = CACHE_PAGE_CACHED;
    refcount_inc(&cp->refs);
    mutex_unlock(&m->m_cmutex);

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
    mutex_lock(&m->m_cmutex);
    cp = mapping_lookup_locked(m, index, true);
    mutex_unlock(&m->m_cmutex);
    if (!cp)
        return NULL;
    /* Wait for any concurrent read() on a newly inserted page to complete. */
    mutex_lock(&cp->mutex);
    return mapping_result(cp);
}

static unsigned int mapping_collect(struct radix_iter *iter,
                                    struct cache_page **pages,
                                    unsigned int limit)
{
    struct cache_page *cp;
    unsigned int nr = 0;

    while (nr < limit && (cp = radix_iter_next(iter)) != NULL) {
        refcount_inc(&cp->refs);
        pages[nr++] = cp;
    }
    return nr;
}

unsigned int mapping_find_range(struct mapping *m, struct range range,
                                struct cache_page **pages, unsigned int max)
{
    DEFINE_RADIX_ITER(iter, &m->m_pages, range, RADIX_PRESENT);
    struct cache_page *cp;
    unsigned int nr;
    unsigned int ready = 0;

    might_sleep();
    mapping_assert_locked(m);
    if (range_empty(range) || !max)
        return 0;

    mutex_lock(&m->m_cmutex);
    nr = mapping_collect(&iter, pages, max);
    mutex_unlock(&m->m_cmutex);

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

static void mapping_read(struct mapping *m, struct cache_page **pages,
                         unsigned int nr)
{
    struct cache_page *clean[MAPPING_READ_MAX];
    unsigned int nr_clean = 0;

    m->m_ops->read(pages, nr);
    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];

        if (cp->error) {
            mutex_lock(&m->m_cmutex);
            mapping_remove_page(m, cp);
            cp->state = 0;
            refcount_dec(&cp->refs);
            mutex_unlock(&m->m_cmutex);
        } else if (!mapping_unevictable(m)) {
            clean[nr_clean++] = cp;
        }
    }
    if (nr_clean) {
        mutex_lock(&m->m_cmutex);
        mapping_lru_add(m, clean, nr_clean);
        mutex_unlock(&m->m_cmutex);
    }
    for (unsigned int i = 0; i < nr; ++i)
        pages[i] = mapping_result(pages[i]);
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
    for (unsigned int i = 0; i < nr; ++i) {
        pages[i] = mapping_lookup(m, first + i, &missing[nr_missing], true);
        if (!pages[i])
            ++nr_missing;
    }

    nr_primary = nr_missing;
    if (nr_primary && ahead) {
        unsigned int extra = MIN(ahead, MAPPING_READ_MAX - nr_missing);

        for (unsigned int i = 0; i < extra; ++i) {
            struct cache_page *cp;

            cp = mapping_lookup(m, first + nr + i, &missing[nr_missing], false);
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
        mapping_read(m, missing, nr_missing);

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
    while (atomic64_read(&cache.nr_dirty) >= cache.limit) {
        uint64_t seq = load_relaxed(&cache.seq);

        mapping_kick_flusher();
        wait_event(&cache.wait, atomic64_read(&cache.nr_dirty) < cache.limit ||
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
    mutex_lock(&m->m_cmutex);
    if (WARN(!m->m_ops->write, "dirty page without a write backend\n") ||
        WARN(!(cp->state & CACHE_PAGE_CACHED), "dirtying a detached cache page\n")) {
        if (!m->m_error)
            m->m_error = -EIO;
    } else if (!(cp->state & CACHE_PAGE_DIRTY)) {
        mapping_lru_del(cp);
        cp->state |= CACHE_PAGE_DIRTY;
        radix_tag_set(&m->m_pages, cp->index, MAPPING_TAG_DIRTY);
        if (++m->m_nr_dirty == 1) {
            mapping_hold(m);
            mutex_lock(&cache.mutex);
            list_add_tail(&m->m_dirty, &cache.mappings);
            mutex_unlock(&cache.mutex);
        }
        kick = atomic64_inc_return_relaxed(&cache.nr_dirty) >= cache.max_dirty;
    }
    mutex_unlock(&m->m_cmutex);
    if (kick)
        mapping_kick_flusher();
}

void mapping_put(struct cache_page *cp)
{
    if (refcount_dec_and_test(&cp->refs)) {
        Assert(!(cp->state & CACHE_PAGE_CACHED),
               "dropping the mapping cache reference with mapping_put\n");
        cache_page_destroy(cp);
    }
}

static bool mapping_drop_dirty(struct mapping *m, unsigned int nr)
{
    atomic64_sub(nr, &cache.nr_dirty);
    m->m_nr_dirty -= nr;
    if (m->m_nr_dirty)
        return false;

    m->m_index = 0;
    mutex_lock(&cache.mutex);
    list_del_init(&m->m_dirty);
    mutex_unlock(&cache.mutex);
    return true;
}

static unsigned int mapping_collect_background(struct mapping *m,
                                               struct cache_page **pages,
                                               unsigned int limit)
{
    DEFINE_RADIX_ITER(iter, &m->m_pages, RANGE_ALL, MAPPING_TAG_DIRTY);
    unsigned int nr;

    mutex_lock(&m->m_cmutex);
    iter.range.start = m->m_index;
    nr = mapping_collect(&iter, pages, limit);
    if (!nr && m->m_index && radix_tagged(&m->m_pages, MAPPING_TAG_DIRTY)) {
        iter.range.start = 0;
        nr = mapping_collect(&iter, pages, limit);
    }
    m->m_index = nr == limit ? iter.range.start : 0;
    mutex_unlock(&m->m_cmutex);
    return nr;
}

static int mapping_write_locked(struct mapping *m, struct cache_page **pages,
                                unsigned int nr)
{
    struct cache_page *dirty[MAPPING_WRITE_MAX];
    int errors[MAPPING_WRITE_MAX];
    unsigned int nr_dirty = 0;
    bool release = false;
    int ret = 0;

    mutex_lock(&m->m_cmutex);
    for (unsigned int i = 0; i < nr; ++i) {
        struct cache_page *cp = pages[i];

        if (!(cp->state & CACHE_PAGE_DIRTY))
            continue;
        mutex_lock(&m->m_mmutex);
        mapping_mkclean(m, cp);
        cp->state &= ~CACHE_PAGE_DIRTY;
        mutex_unlock(&m->m_mmutex);
        radix_tag_clear(&m->m_pages, cp->index, MAPPING_TAG_DIRTY);
        radix_tag_set(&m->m_pages, cp->index, MAPPING_TAG_WRITEBACK);
        dirty[nr_dirty++] = cp;
    }
    if (nr_dirty) {
        release = mapping_drop_dirty(m, nr_dirty);
        vmstat_add(VMSTAT_WRITEBACK, nr_dirty);
    }
    mutex_unlock(&m->m_cmutex);

    if (nr_dirty) {
        m->m_ops->write(dirty, nr_dirty, errors);
        mutex_lock(&m->m_cmutex);
        for (unsigned int i = 0; i < nr_dirty; ++i) {
            if (errors[i]) {
                m->m_error = errors[i];
                if (!ret)
                    ret = errors[i];
            }
            radix_tag_clear(&m->m_pages, dirty[i]->index, MAPPING_TAG_WRITEBACK);
        }
        vmstat_add(VMSTAT_WRITEBACK, -(long)nr_dirty);
        mapping_lru_add(m, dirty, nr_dirty);
        mutex_unlock(&m->m_cmutex);
    }
    for (unsigned int i = 0; i < nr; ++i) {
        mutex_unlock(&pages[i]->mutex);
        mapping_put(pages[i]);
    }
    if (release)
        mapping_release(m);
    if (nr_dirty)
        mapping_notify();
    return ret;
}

static int mapping_write(struct mapping *m, struct cache_page **pages,
                         unsigned int nr)
{
    int ret = 0;

    while (nr) {
        unsigned int batch = 1;
        int err;

        mutex_lock(&pages[0]->mutex);
        while (batch < nr && mutex_trylock(&pages[batch]->mutex))
            batch++;
        err = mapping_write_locked(m, pages, batch);
        if (err && !ret)
            ret = err;
        pages += batch;
        nr -= batch;
    }
    return ret;
}

static void mapping_wait_writeback(struct mapping *m)
{
    DEFINE_RADIX_ITER(iter, &m->m_pages, RANGE_ALL, MAPPING_TAG_WRITEBACK);

    for (;;) {
        struct cache_page *cp;

        mutex_lock(&m->m_cmutex);
        cp = radix_iter_next(&iter);
        if (cp)
            refcount_inc(&cp->refs);
        mutex_unlock(&m->m_cmutex);
        if (!cp)
            return;
        mutex_lock(&cp->mutex);
        mutex_unlock(&cp->mutex);
        mapping_put(cp);
    }
}

int mapping_flush(struct mapping *m)
{
    struct cache_page *pages[MAPPING_WRITE_MAX];
    DEFINE_RADIX_ITER(iter, &m->m_pages, RANGE_ALL, MAPPING_TAG_DIRTY);
    int ret;

    might_sleep();
    mapping_assert_locked(m);
    mutex_lock(&m->m_cmutex);
    ret = m->m_error;
    mutex_unlock(&m->m_cmutex);
    while (!range_empty(iter.range)) {
        unsigned int nr;
        int err;

        mutex_lock(&m->m_cmutex);
        nr = mapping_collect(&iter, pages, ARRLEN(pages));
        mutex_unlock(&m->m_cmutex);
        if (!nr)
            break;
        err = mapping_write(m, pages, nr);
        if (err && !ret)
            ret = err;
    }
    mapping_wait_writeback(m);
    if (!ret) {
        mutex_lock(&m->m_cmutex);
        ret = m->m_error;
        mutex_unlock(&m->m_cmutex);
    }
    return ret;
}

size_t mapping_purge(struct mapping *m, struct range range)
{
    DEFINE_RADIX_ITER(iter, &m->m_pages, range, RADIX_PRESENT);
    size_t purged = 0;
    bool purged_dirty = false;

    mapping_assert_locked(m);
    for (;;) {
        struct cache_page *victim;
        bool release = false;

        mutex_lock(&m->m_cmutex);
        victim = radix_iter_next(&iter);
        if (victim)
            refcount_inc(&victim->refs);
        mutex_unlock(&m->m_cmutex);
        if (!victim)
            break;

        mutex_lock(&victim->mutex);
        mutex_lock(&m->m_cmutex);
        if (victim->state & CACHE_PAGE_CACHED) {
            if (victim->state & CACHE_PAGE_DIRTY) {
                release = mapping_drop_dirty(m, 1);
                purged_dirty = true;
            } else if (!mapping_unevictable(m)) {
                mapping_lru_del(victim);
            }
            mapping_remove_page(m, victim);
            mutex_lock(&m->m_mmutex);
            victim->state = 0;
            mapping_unmap(m, victim);
            mutex_unlock(&m->m_mmutex);
            refcount_dec(&victim->refs);
            purged++;
        }
        mutex_unlock(&m->m_cmutex);
        mutex_unlock(&victim->mutex);
        mapping_put(victim);
        if (release)
            mapping_release(m);
    }
    if (purged_dirty)
        mapping_notify();
    return purged;
}

void mapping_reset(struct mapping *m)
{
    mapping_purge(m, RANGE_ALL);
    mutex_lock(&m->m_cmutex);
    m->m_error = 0;
    m->m_index = 0;
    mutex_unlock(&m->m_cmutex);
}

static struct mapping *mapping_pick_dirty(struct list_head *queue)
{
    struct mapping *m = NULL;

    mutex_lock(&cache.mutex);
    if (!list_empty(queue)) {
        m = list_first_entry(queue, struct mapping, m_dirty);
        mapping_hold(m);
        list_move_tail(&m->m_dirty, &cache.mappings);
    }
    mutex_unlock(&cache.mutex);
    return m;
}

static void mapping_write_background(void)
{
    struct cache_page *pages[MAPPING_WRITE_MAX];
    unsigned long remaining;

    assert_mutex_locked(&mwbmanager.wbmutex);
    remaining = atomic64_read(&cache.nr_dirty);
    while (remaining) {
        struct mapping *m = mapping_pick_dirty(&cache.mappings);
        unsigned int nr;
        int ret = 0;

        if (!m)
            break;
        if (m->m_mutex)
            mutex_lock(m->m_mutex);
        nr = mapping_collect_background(
            m, pages, MIN_T(unsigned long, remaining, ARRLEN(pages)));
        if (nr)
            ret = mapping_write(m, pages, nr);
        if (m->m_mutex)
            mutex_unlock(m->m_mutex);
        mapping_release(m);
        if (ret)
            pr_warn("mapping writeback failed (%d)\n", ret);
        remaining -= nr ? nr : 1;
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

static void mapping_write_all(void)
{
    LIST_HEAD(pending);
    struct mapping *m;

    assert_mutex_locked(&mwbmanager.wbmutex);
    mutex_lock(&cache.mutex);
    list_splice_init(&cache.mappings, &pending);
    mutex_unlock(&cache.mutex);

    while ((m = mapping_pick_dirty(&pending))) {
        int ret;

        if (m->m_mutex)
            mutex_lock(m->m_mutex);
        ret = mapping_flush(m);
        if (m->m_mutex)
            mutex_unlock(m->m_mutex);
        mapping_release(m);
        if (ret)
            pr_warn("mapping writeback failed (%d)\n", ret);
    }
    mapping_notify();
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
    mapping_write_background();
    mutex_unlock(&mwbmanager.wbmutex);
    workqueue_enqueue_timeout(mwbmanager.wq, &mwbmanager.work, period);
}

static int mapping_cache_init(void)
{
    for (unsigned int i = 0; i < MAPPING_LRUS; ++i) {
        mutex_init(&cache.lrus[i].lock);
        INIT_LIST_HEAD(&cache.lrus[i].pages);
    }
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
MODULE_INIT(mapping_cache_init, MODULE_ORDER_MAPPING);
