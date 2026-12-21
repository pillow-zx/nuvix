#ifndef _NUVIX_NETBUFF_H
#define _NUVIX_NETBUFF_H

#include <nuvix/assert.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/cleanup.h>
#include <nuvix/list.h>
#include <nuvix/refcount.h>

enum netbuff_pkt_type {
    NETBUFF_PKT_HOST = 0,
    NETBUFF_PKT_BROADCAST,
    NETBUFF_PKT_MULTICAST,
    NETBUFF_PKT_LOOPBACK,
};

struct netdev;

struct netbuff {
    refcount_t ref;
    struct list_head node;
    struct netdev *dev;
    uint8_t pkt_type;
    uint8_t *head;
    uint8_t *data;
    uint8_t *tail;
    uint8_t *end;
    uint8_t cb[32] __aligned(8);
    uint8_t storage[];
};

struct netbuff *netbuff_alloc(size_t capacity, unsigned long flags);
struct netbuff *netbuff_copy(const struct netbuff *nb, unsigned long flags);
void netbuff_free(struct netbuff *nb);

DECLARE_FREE(netbuff, struct netbuff *, if (_T) netbuff_free(_T))

static __always_inline size_t netbuff_len(const struct netbuff *nb)
{
    return (size_t)(nb->tail - nb->data);
}

static __always_inline size_t netbuff_headroom(const struct netbuff *nb)
{
    return (size_t)(nb->data - nb->head);
}

static __always_inline size_t netbuff_tailroom(const struct netbuff *nb)
{
    return (size_t)(nb->end - nb->tail);
}

static __always_inline void netbuff_reserve(struct netbuff *nb, size_t len)
{
    if (WARN(nb->data != nb->tail || len > netbuff_tailroom(nb),
             "netbuff_reserve overflow\n"))
        return;
    nb->data += len;
    nb->tail += len;
}

static __always_inline struct netbuff *netbuff_get(struct netbuff *nb)
{
    if (nb)
        refcount_inc(&nb->ref);
    return nb;
}

static __always_inline void *netbuff_put(struct netbuff *nb, size_t len)
{
    void *p;

    if (WARN(len > netbuff_tailroom(nb), "netbuff_put overflow\n"))
        return NULL;
    p = nb->tail;
    nb->tail += len;
    return p;
}

static __always_inline void *netbuff_push(struct netbuff *nb, size_t len)
{
    if (WARN(len > netbuff_headroom(nb), "netbuff_push underflow\n"))
        return NULL;
    nb->data -= len;
    return nb->data;
}

static __always_inline void *netbuff_pull(struct netbuff *nb, size_t len)
{
    void *p;

    if (WARN(len > netbuff_len(nb), "netbuff_pull underflow\n"))
        return NULL;
    p = nb->data;
    nb->data += len;
    return p;
}

static __always_inline void netbuff_trim(struct netbuff *nb, size_t len)
{
    if (len < netbuff_len(nb))
        nb->tail = nb->data + len;
}

#endif /* _NUVIX_NETBUFF_H */
