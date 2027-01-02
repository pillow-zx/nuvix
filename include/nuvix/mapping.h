#ifndef _NUVIX_MAPPING_H
#define _NUVIX_MAPPING_H

#include <nuvix/atomic.h>
#include <nuvix/bitops.h>
#include <nuvix/cleanup.h>
#include <nuvix/ctypes.h>
#include <nuvix/list.h>
#include <nuvix/mutex.h>
#include <nuvix/radix.h>
#include <nuvix/range.h>
#include <nuvix/refcount.h>
#include <nuvix/layout.h>
#include <nuvix/page.h>

struct cache_page;
struct kiov;
struct mapping;
struct page;

#define MAPPING_READ_MAX  16
#define MAPPING_WRITE_MAX 32

// clang-format off
struct mapping_operations {
    void        (*get)      (struct mapping *m);
    void        (*put)      (struct mapping *m);
    void        (*read)     (struct cache_page *const *pages, unsigned int nr);
    void        (*write)    (struct cache_page *const *pages, unsigned int nr, int *errors);
    int         (*mkwrite)  (struct mapping *m, uint64_t index);
    ssize_t     (*commit)   (struct mapping *m, loff_t pos, struct kiov *iov, size_t len);
};
// clang-format on

#define MAPPING_UNEVICTABLE BIT(0)

struct mapping {
    const struct mapping_operations *m_ops;
    struct mutex *m_mutex;
    struct mutex m_cmutex;
    struct radix_tree m_pages;
    unsigned long m_nr_pages;
    uint64_t m_index;
    struct list_head m_dirty;
    unsigned long m_nr_dirty;
    struct mutex m_mmutex;
    struct list_head m_vmas;
    unsigned int m_flags;
    int m_error;
};

#define CACHE_PAGE_CACHED     BIT(0)
#define CACHE_PAGE_DIRTY      BIT(1)
#define CACHE_PAGE_REFERENCED BIT(2)

struct cache_page {
    struct list_head lru;
    struct page *page;
    struct mapping *mapping;
    uint64_t index;
    refcount_t refs;
    struct mutex mutex;
    unsigned int state;
    int error;
};

static inline unsigned long mapping_nr_pages(const struct mapping *m)
{
    return load_relaxed(&m->m_nr_pages);
}

static inline bool mapping_unevictable(const struct mapping *m)
{
    return !!(m->m_flags & MAPPING_UNEVICTABLE);
}

static inline void *mapping_data(const struct cache_page *cp)
{
    return page_to_virt(cp->page);
}

void mapping_init(struct mapping *m, const struct mapping_operations *ops,
                  struct mutex *mutex, unsigned int flags);

struct cache_page *mapping_find_get(struct mapping *m, uint64_t index);

unsigned int mapping_find_range(struct mapping *m, struct range range,
                                struct cache_page **pages, unsigned int max);

bool mapping_get_ahead(struct mapping *m, uint64_t first, unsigned int nr,
                       unsigned int ahead, struct cache_page **pages);

void mapping_get(struct mapping *m, uint64_t first, unsigned int nr,
                 struct cache_page **pages);

void mapping_dirty(struct cache_page *cp);

void mapping_balance(const struct mapping *m);

void mapping_put(struct cache_page *cp);

int mapping_flush(struct mapping *m);

void mapping_wblock(void);
void mapping_wbunlock(void);

void mapping_sync(void);

size_t mapping_purge(struct mapping *m, struct range range);

void mapping_reset(struct mapping *m);

unsigned long mapping_reclaim(unsigned long target);

unsigned long mapping_clean_pages(void);
unsigned long mapping_dirty_pages(void);
unsigned long mapping_reclaimable_pages(void);

DECLARE_FREE(cache_page, struct cache_page *, if (_T) mapping_put(_T))

#endif /* ifndef _NUVIX_MAPPING_H */
