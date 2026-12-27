#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/refcount.h>
#include <nuvix/string.h>

#include "unix.h"

struct unixaddr *unixaddr_alloc(const char *path, size_t len,
                                unsigned long flags)
{
    struct unixaddr *addr;

    if (!len || len > UNIX_PATH_MAX)
        return NULL;

    addr = kmalloc(sizeof(*addr), flags | ALLOC_ZERO);
    if (!addr)
        return NULL;

    refcount_set(&addr->ref, 1);
    addr->name.family = AF_UNIX;
    memcpy(addr->name.path, path, len);
    addr->len = (socklen_t)(offsetof(struct sockaddr_unix, path) + len + 1U);
    return addr;
}

struct unixaddr *unixaddr_get(struct unixaddr *addr)
{
    if (addr)
        refcount_inc(&addr->ref);
    return addr;
}

void unixaddr_put(struct unixaddr *addr)
{
    if (!addr || !refcount_dec_and_test(&addr->ref))
        return;
    kfree(addr);
}

struct unixmsg *unixmsg_from_kiov(struct kiov *iov, size_t len)
{
    size_t total;
    struct unixmsg *msg;

    if (len > iov->count)
        return ERR_PTR(-EINVAL);
    if (check_add_overflow(sizeof(*msg), len, &total))
        return ERR_PTR(-ENOMEM);

    msg = kmalloc(total, ALLOC_WAIT);
    if (!msg)
        return ERR_PTR(-ENOMEM);

    INIT_LIST_HEAD(&msg->node);
    msg->addr = NULL;
    msg->len = len;
    msg->off = 0;

    if (len && copy_from_kiov(msg->data, len, iov) != len) {
        unixmsg_free(msg);
        return ERR_PTR(-EFAULT);
    }
    return msg;
}

void unixmsg_free(struct unixmsg *msg)
{
    if (!msg)
        return;
    unixaddr_put(msg->addr);
    kfree(msg);
}

void unixmsg_free_list(struct list_head *list)
{
    struct unixmsg *msg;
    struct unixmsg *next;

    list_for_each_entry_safe (msg, next, list, node) {
        list_del_init(&msg->node);
        unixmsg_free(msg);
    }
}

void unixqueue_push(struct unixqueue *q, struct unixmsg *msg)
{
    list_add_tail(&msg->node, &q->head);
    q->bytes += unixmsg_avail(msg);
    q->count++;
}

struct unixmsg *unixqueue_peek(const struct unixqueue *q)
{
    if (list_empty(&q->head))
        return NULL;
    return list_first_entry(&q->head, struct unixmsg, node);
}

struct unixmsg *unixqueue_pop(struct unixqueue *q)
{
    struct unixmsg *msg = unixqueue_peek(q);

    if (!msg)
        return NULL;

    list_del_init(&msg->node);
    q->bytes -= unixmsg_avail(msg);
    q->count--;
    return msg;
}

struct unixmsg *unixqueue_consume(struct unixqueue *q, struct unixmsg *msg,
                                  size_t len)
{
    if (WARN(msg != unixqueue_peek(q), "consuming non-head unixmsg\n"))
        return NULL;
    if (WARN(len > unixmsg_avail(msg), "unixmsg consume overflow\n"))
        return NULL;

    msg->off += len;
    q->bytes -= len;
    if (msg->off < msg->len)
        return NULL;

    list_del_init(&msg->node);
    q->count--;
    return msg;
}

void unixqueue_splice(struct unixqueue *q, struct list_head *out)
{
    list_splice_tail_init(&q->head, out);
    q->bytes = 0;
    q->count = 0;
}

void unixqueue_purge(struct unixqueue *q)
{
    LIST_HEAD(list);

    unixqueue_splice(q, &list);
    unixmsg_free_list(&list);
}
