#ifndef _NUVIX_NET_UNIX_H
#define _NUVIX_NET_UNIX_H

#include <nuvix/assert.h>
#include <nuvix/cleanup.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/hlist.h>
#include <nuvix/kiov.h>
#include <nuvix/list.h>
#include <nuvix/mutex.h>
#include <nuvix/path.h>
#include <nuvix/refcount.h>
#include <nuvix/wait.h>

#include "sock.h"

static_assert(offsetof(struct sockaddr_unix, path) + UNIX_PATH_MAX + 1U <=
                  sizeof(struct sockaddr_storage),
              "sockaddr_unix plus nul exceeds sockaddr_storage");

#define UNIX_F_SHUT_RD (1U << 0)
#define UNIX_F_SHUT_WR (1U << 1)

enum unix_state {
    UNIX_UNCONNECTED = 0,
    UNIX_LISTEN,
    UNIX_CONNECTED,
    UNIX_CLOSED,
};

struct unixaddr {
    refcount_t ref;
    socklen_t len;
    struct sockaddr_unix name;
    char nul;
};

static_assert(offsetof(struct unixaddr, nul) ==
                  offsetof(struct unixaddr, name) +
                      sizeof(struct sockaddr_unix),
              "unixaddr nul must follow sockaddr_unix");

struct unixmsg {
    struct list_head node;
    struct unixaddr *addr;
    size_t len;
    size_t off;
    uint8_t data[];
};

struct unixqueue {
    struct list_head head;
    size_t bytes;
    size_t count;
};

struct unixsock {
    struct sock sk;

    struct mutex ctl_lock;
    struct mutex recv_lock;
    struct wait_queue wq;

    struct hlist_node hash_node;
    struct path path;
    struct unixaddr *addr;

    enum unix_state state;
    uint32_t flags;

    struct unixsock *peer;
    struct unixqueue rxq;

    struct list_head accept_node;
    struct list_head accept_queue;
    uint32_t accept_count;
    uint32_t backlog;
};

static inline struct unixsock *to_unixsock(struct sock *sk)
{
    return container_of(sk, struct unixsock, sk);
}

struct unixaddr *unixaddr_alloc(const char *path, size_t len, unsigned long flags);
struct unixaddr *unixaddr_get(struct unixaddr *addr);
void unixaddr_put(struct unixaddr *addr);
DECLARE_FREE(unixaddr, struct unixaddr *, if (_T) unixaddr_put(_T))

struct unixmsg *unixmsg_from_kiov(struct kiov *iov, size_t len);
void unixmsg_free(struct unixmsg *msg);
void unixmsg_free_list(struct list_head *list);
DECLARE_FREE(unixmsg, struct unixmsg *, if (_T) unixmsg_free(_T))

static inline size_t unixmsg_avail(const struct unixmsg *msg)
{
    return msg->len - msg->off;
}

static inline void unixqueue_init(struct unixqueue *q)
{
    INIT_LIST_HEAD(&q->head);
    q->bytes = 0;
    q->count = 0;
}

static inline bool unixqueue_empty(const struct unixqueue *q)
{
    return list_empty(&q->head);
}

void unixqueue_push(struct unixqueue *q, struct unixmsg *msg);
struct unixmsg *unixqueue_peek(const struct unixqueue *q);
struct unixmsg *unixqueue_pop(struct unixqueue *q);
struct unixmsg *unixqueue_consume(struct unixqueue *q, struct unixmsg *msg,
                                  size_t len);
void unixqueue_splice(struct unixqueue *q, struct list_head *out);
void unixqueue_purge(struct unixqueue *q);

struct sock *unixsock_create(int type);
int unixsock_pair(int type, struct sock *pair[2]);

#endif /* _NUVIX_NET_UNIX_H */
