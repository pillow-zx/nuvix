#ifndef _NUVIX_MAPPING_H
#define _NUVIX_MAPPING_H

#include <nuvix/bitops.h>
#include <nuvix/cleanup.h>
#include <nuvix/ctypes.h>
#include <nuvix/hlist.h>
#include <nuvix/list.h>
#include <nuvix/mutex.h>
#include <nuvix/refcount.h>
#include <nuvix/layout.h>
#include <nuvix/page.h>

struct cache_page;
struct mapping;
struct page;

#define MAPPING_READ_MAX  4
#define MAPPING_WRITE_MAX 32

struct mapping_ops {
    void (*get)(struct mapping *m);
    void (*put)(struct mapping *m);
    void (*read)(struct cache_page *const *pages, unsigned int nr);
    void (*write)(struct cache_page *const *pages, unsigned int nr,
                  int *errors);
};

#define MAPPING_UNEVICTABLE BIT(0)

struct mapping {
    const struct mapping_ops *m_ops;
    struct mutex *mutex;
    struct hlist_head pages;
    unsigned int flags;
    int m_error;
};

#define CACHE_PAGE_DIRTY BIT(0)

struct cache_page {
    struct hlist_node hash;
    struct hlist_node mnode;
    struct list_head list;
    struct page *page;
    struct mapping *mapping;
    uint64_t index;
    refcount_t refs;
    struct mutex mutex;
    int error;
    unsigned int state;
};

static inline void *mapping_data(const struct cache_page *cp)
{
    return (void *)__va(page_to_phys(cp->page));
}

struct cache_page *mapping_find_get(struct mapping *m, uint64_t index);

void mapping_get(struct mapping *m, uint64_t first, unsigned int nr,
                 struct cache_page **pages);

void mapping_dirty(struct cache_page *cp);

void mapping_put(struct cache_page *cp);

int mapping_flush(struct mapping *m);

void mapping_wblock(void);
void mapping_wbunlock(void);

void mapping_sync(void);

size_t mapping_purge(struct mapping *m, uint64_t start, uint64_t end);

void mapping_reset(struct mapping *m);

DECLARE_FREE(cache_page, struct cache_page *, if (_T) mapping_put(_T))

#endif /* ifndef _NUVIX_MAPPING_H */
