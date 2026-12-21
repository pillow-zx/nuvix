#include <nuvix/alloc.h>
#include <nuvix/netbuff.h>
#include <nuvix/string.h>

struct netbuff *netbuff_alloc(size_t capacity, unsigned long flags)
{
    size_t total;
    struct netbuff *nb;

    if (check_add_overflow(sizeof(*nb), capacity, &total))
        return NULL;

    nb = kmalloc(total, flags);
    if (!nb)
        return NULL;

    refcount_set(&nb->ref, 1);
    INIT_LIST_HEAD(&nb->node);
    nb->dev = NULL;
    nb->pkt_type = NETBUFF_PKT_HOST;
    nb->head = nb->storage;
    nb->data = nb->storage;
    nb->tail = nb->storage;
    nb->end = nb->storage + capacity;
    return nb;
}

struct netbuff *netbuff_copy(const struct netbuff *nb, unsigned long flags)
{
    size_t headroom = netbuff_headroom(nb);
    size_t len = netbuff_len(nb);
    struct netbuff *copy;

    copy = netbuff_alloc(headroom + len, flags);
    if (!copy)
        return NULL;

    copy->dev = nb->dev;
    copy->pkt_type = nb->pkt_type;
    memcpy(copy->cb, nb->cb, sizeof(nb->cb));
    netbuff_reserve(copy, headroom);
    if (len) {
        void *dst = netbuff_put(copy, len);

        memcpy(dst, nb->data, len);
    }
    return copy;
}

void netbuff_free(struct netbuff *nb)
{
    if (!nb || !refcount_dec_and_test(&nb->ref))
        return;
    kfree(nb);
}
