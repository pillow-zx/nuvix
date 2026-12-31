#ifndef _NUVIX_RANGE_H
#define _NUVIX_RANGE_H

#include <nuvix/ctypes.h>
#include <nuvix/math.h>

struct range {
    uint64_t start;
    uint64_t end;
};

#define RANGE_INIT(s, e)         ((struct range){.start = (s), .end = (e)})
#define RANGE_ALL                RANGE_INIT(0, UINT64_MAX)
#define DEFINE_RANGE(name, s, e) struct range name = RANGE_INIT(s, e)

static __always_inline bool range_empty(struct range r)
{
    return r.start >= r.end;
}

static __always_inline uint64_t range_len(struct range r)
{
    return range_empty(r) ? 0 : r.end - r.start;
}

static __always_inline bool range_contains(struct range r, uint64_t addr)
{
    return addr >= r.start && addr < r.end;
}

static __always_inline bool range_overlaps(struct range a, struct range b)
{
    return !range_empty(a) && !range_empty(b) && a.start < b.end &&
           b.start < a.end;
}

static __always_inline void range_reset(struct range *r)
{
    *r = RANGE_INIT(0, 0);
}

static __always_inline void range_extend(struct range *r, uint64_t start,
                                         uint64_t end)
{
    if (start >= end)
        return;
    if (range_empty(*r)) {
        *r = RANGE_INIT(start, end);
        return;
    }
    r->start = MIN(r->start, start);
    r->end = MAX(r->end, end);
}

#endif /* _NUVIX_RANGE_H */
