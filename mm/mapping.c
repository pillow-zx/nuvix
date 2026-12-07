#include <nuvix/assert.h>
#include <nuvix/completion.h>
#include <nuvix/errno.h>
#include <nuvix/hashtable.h>
#include <nuvix/mapping.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/page.h>
#include <nuvix/printk.h>
#include <nuvix/sched.h>
#include <nuvix/slab.h>
#include <nuvix/task.h>
#include <nuvix/time.h>

struct mapping_cache {
    struct hlist_head *table;
    struct list_head dirty;
    struct list_head lru;
    struct mutex mutex;
    unsigned int nr_cache;
    unsigned int nr_dirty;
    size_t limit;
};

static struct mapping_cache cache;
static DEFINE_MUTEX(wbmutex);
static DEFINE_COMPLETION(completion);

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

static inline size_t nr_bucketsr(void)
{
    return MAX(DIV_ROUND_UP(cache.limit, 4), (size_t)1);
}

static inline struct hlist_head *mapping_bucket(const struct mapping *m,
                                                uint64_t index)
{
    uint64_t key = (uint64_t)(uintptr_t)m ^ index;

    return &cache.table[hash_64(key, 32) % nr_bucketsr()];
}

static inline struct cache_page *mapping_find(struct mapping *m, uint64_t index)
{
    struct cache_page *cp;

    hlist_for_each_entry (cp, mapping_bucket(m, index), hash) {
        if (cp->mapping == m && cp->index == index)
            return cp;
    }
    return NULL;
}

static inline void cache_page_destroy(struct cache_page *cp)
{
    free_page(cp->page);
    kfree(cp);
}

static inline bool mapping_unevictable(const struct mapping *m)
{
    return !!(m->flags & MAPPING_UNEVICTABLE);
}

static inline void mapping_link(struct cache_page *cp)
{
    if (cp->state || mapping_unevictable(cp->mapping))
        return;
    list_del_init(&cp->list);
    if (hash_hashed(&cp->hash) && refcount_read(&cp->refs) == 1)
        list_add_tail(&cp->list, &cache.lru);
}

static bool mapping_make_room(void)
{
    struct cache_page *victim;

    if (cache.nr_cache < cache.limit)
        return true;
    if (list_empty(&cache.lru))
        return false;

    victim = list_first_entry(&cache.lru, struct cache_page, list);
    Assert(refcount_read(&victim->refs) == 1 && !victim->state,
           "busy page on the mapping LRU\n");
    list_del_init(&victim->list);
    hash_del(&victim->hash);
    hlist_del(&victim->mnode);
    cache.nr_cache--;
    cache_page_destroy(victim);
    return true;
}

static void mapping_kick_flusher(void)
{
    unsigned long flags;

    spin_lock_irqsave(&completion.wait.lock, flags);
    if (!completion.done) {
        completion.done = 1;
        wake_up_one_locked(&completion.wait);
    }
    spin_unlock_irqrestore(&completion.wait.lock, flags);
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

    page = alloc_page();
    if (!page)
        return ERR_PTR(-ENOMEM);
    cp = kzalloc(sizeof(*cp));
    if (!cp) {
        free_page(page);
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
    if (!mapping_unevictable(m) && !mapping_make_room()) {
        bool dirty = cache.nr_dirty != 0;

        mutex_unlock(&cache.mutex);
        mutex_unlock(&cp->mutex);
        cache_page_destroy(cp);
        if (dirty)
            mapping_kick_flusher();
        return ERR_PTR(-ENOMEM);
    }
    refcount_inc(&cp->refs);
    hlist_add_head(&cp->hash, mapping_bucket(m, index));
    hlist_add_head(&cp->mnode, &m->pages);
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

void mapping_get(struct mapping *m, uint64_t first, unsigned int nr,
                 struct cache_page **pages)
{
    struct cache_page *missing[MAPPING_READ_MAX];
    unsigned int nr_missing = 0;
    unsigned int next = 0;

    might_sleep();
    mapping_assert_locked(m);
    for (unsigned int i = 0; i < nr; ++i) {
        pages[i] = mapping_lookup(m, first + i, &missing[nr_missing]);
        if (!pages[i])
            ++nr_missing;
    }

    if (nr_missing)
        m->m_ops->read(missing, nr_missing);
    for (unsigned int i = 0; i < nr_missing; ++i) {
        struct cache_page *cp = missing[i];

        if (cp->error) {
            mutex_lock(&cache.mutex);
            hash_del(&cp->hash);
            hlist_del(&cp->mnode);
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
            pages[i] = missing[next++];
        } else if (!IS_ERR(cp)) {
            mutex_lock(&cp->mutex);
            pages[i] = mapping_result(cp);
        }
    }
}

void mapping_dirty(struct cache_page *cp)
{
    struct mapping *m = cp->mapping;
    bool kick = false;

    mapping_assert_locked(m);
    assert_mutex_locked(&cp->mutex);
    if (mapping_unevictable(m))
        return;
    Assert(m->m_ops->write, "dirty page without a write backend\n");
    mutex_lock(&cache.mutex);
    Assert(hash_hashed(&cp->hash), "dirtying a detached cache page\n");
    if (!(cp->state & CACHE_PAGE_DIRTY)) {
        mapping_hold(m);
        cp->state |= CACHE_PAGE_DIRTY;
        cache.nr_dirty++;
        list_move_tail(&cp->list, &cache.dirty);
        kick = cache.nr_dirty >= cache.limit * 3 / 4;
    }
    mutex_unlock(&cache.mutex);
    if (kick)
        mapping_kick_flusher();
}

void mapping_put(struct cache_page *cp)
{
    mutex_lock(&cache.mutex);
    if (refcount_dec_and_test(&cp->refs)) {
        Assert(!hash_hashed(&cp->hash),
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
        bool is_dirty;

        mutex_lock(&cp->mutex);
        mutex_lock(&cache.mutex);
        is_dirty = cp->state & CACHE_PAGE_DIRTY;
        mutex_unlock(&cache.mutex);
        if (!is_dirty) {
            mutex_unlock(&cp->mutex);
            continue;
        }
        dirty[nr_dirty++] = cp;
    }
    if (!nr_dirty)
        return 0;

    m->m_ops->write(dirty, nr_dirty, errors);

    mutex_lock(&cache.mutex);
    for (unsigned int i = 0; i < nr_dirty; ++i) {
        dirty[i]->state = 0;
        cache.nr_dirty--;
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
            m, pages, MIN(remaining, (unsigned int)ARRLEN(pages)));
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

    mapping_assert_locked(m);
    for (;;) {
        struct cache_page *victim = NULL;
        bool dirty = false;

        mutex_lock(&cache.mutex);
        if (end - start == 1) {
            victim = mapping_find(m, start);
        } else {
            struct cache_page *cp;

            hlist_for_each_entry (cp, &m->pages, mnode) {
                if (cp->index >= start && cp->index < end) {
                    victim = cp;
                    break;
                }
            }
        }
        if (victim)
            refcount_inc(&victim->refs);
        mutex_unlock(&cache.mutex);
        if (!victim)
            break;

        mutex_lock(&victim->mutex);
        mutex_lock(&cache.mutex);
        if (hash_hashed(&victim->hash)) {
            dirty = victim->state & CACHE_PAGE_DIRTY;
            if (dirty)
                cache.nr_dirty--;
            victim->state = 0;
            hash_del(&victim->hash);
            hlist_del(&victim->mnode);
            list_del_init(&victim->list);
            if (!mapping_unevictable(m))
                cache.nr_cache--;
            refcount_dec(&victim->refs);
            purged++;
        }
        mutex_unlock(&cache.mutex);
        mutex_unlock(&victim->mutex);
        mapping_put(victim);
        if (dirty)
            mapping_release(m);
    }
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

    assert_mutex_locked(&wbmutex);
    mutex_lock(&cache.mutex);
    remaining = cache.nr_dirty;
    mutex_unlock(&cache.mutex);
    while (remaining) {
        unsigned int nr = mapping_collect(
            NULL, pages, MIN(remaining, (unsigned int)ARRLEN(pages)));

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
}

void mapping_wblock(void)
{
    mutex_lock(&wbmutex);
}

void mapping_wbunlock(void)
{
    mutex_unlock(&wbmutex);
}

void mapping_sync(void)
{
    mapping_write_all();
    /* Inode eviction during the first pass can dirty metadata. */
    mapping_write_all();
}

static int mapping_flusher(void *arg)
{
    uint64_t period = time_ticks_from_ms(30 * MSEC_PER_SEC);

    (void)arg;
    for (;;) {
        (void)wait_for_completion_until(&completion, time_read() + period);
        mutex_lock(&wbmutex);
        mapping_write_all();
        mutex_unlock(&wbmutex);
    }
    return 0;
}

static int mapping_init(void)
{
    struct task *flusher __free(task_put) = NULL;
    struct hlist_head *table __free(kfree) = NULL;

    cache.limit = managed_pages() / 4;
    table = kzalloc(nr_bucketsr() * sizeof(*table));
    if (!table)
        return -ENOMEM;

    INIT_LIST_HEAD(&cache.dirty);
    INIT_LIST_HEAD(&cache.lru);
    mutex_init(&cache.mutex);

    flusher = ktask_alloc(mapping_flusher, NULL);
    if (!flusher)
        return -ENOMEM;
    cache.table = move(table);
    sched_publish(flusher);
    return 0;
}
MODULE_INIT(mapping_init, 100);
