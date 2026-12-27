#include <nuvix/alloc.h>
#include <nuvix/atomic.h>
#include <nuvix/cleanup.h>
#include <nuvix/errno.h>
#include <nuvix/hashtable.h>
#include <nuvix/math.h>
#include <nuvix/spinlock.h>
#include <nuvix/stat.h>
#include <nuvix/string.h>
#include <nuvix/vfs.h>

#include "unix.h"

#define UNIX_HASH_BITS      6
#define UNIX_STREAM_CHUNK   (16U * 1024U)
#define UNIX_DGRAM_MAX_QLEN 128U

static struct {
    DECLARE_SPINLOCK(lock);
    DECLARE_HASHTABLE(buckets, UNIX_HASH_BITS);
} unixtable = {
    .lock = SPINLOCK_INITIALIZER,
};

static int unix_parse_addr(const struct sockaddr_storage *addr,
                           socklen_t addrlen, char *path, size_t *out_len)
{
    const struct sockaddr_unix *sun = (const struct sockaddr_unix *)addr;
    size_t max_len;
    size_t len;

    if (addrlen <= offsetof(struct sockaddr_unix, path) ||
        addrlen > sizeof(*sun))
        return -EINVAL;
    if (sun->family != AF_UNIX)
        return -EINVAL;
    if (sun->path[0] == '\0')
        return -EINVAL;

    max_len = addrlen - offsetof(struct sockaddr_unix, path);
    len = strnlen(sun->path, max_len);

    memcpy(path, sun->path, len);
    path[len] = '\0';
    if (out_len)
        *out_len = len;
    return 0;
}

static void unixtable_insert(struct unixsock *usk)
{
    struct inode *inode = usk->path.dentry->d_inode;
    unsigned long flags;

    spin_lock_irqsave(&unixtable.lock, flags);
    sock_get(&usk->sk);
    hash_add(unixtable.buckets, &usk->hash_node, (uintptr_t)inode);
    spin_unlock_irqrestore(&unixtable.lock, flags);
}

static void unixtable_remove(struct unixsock *usk)
{
    unsigned long flags;
    bool unlinked = false;

    spin_lock_irqsave(&unixtable.lock, flags);
    if (hash_hashed(&usk->hash_node)) {
        hash_del(&usk->hash_node);
        unlinked = true;
    }
    spin_unlock_irqrestore(&unixtable.lock, flags);

    if (unlinked)
        sock_put(&usk->sk);
}

static struct unixsock *unixtable_lookup(const struct inode *inode)
{
    struct unixsock *usk;
    unsigned long flags;

    spin_lock_irqsave(&unixtable.lock, flags);
    hash_for_each_possible (unixtable.buckets, usk, hash_node,
                            (uintptr_t)inode) {
        if (usk->path.dentry->d_inode == inode) {
            sock_get(&usk->sk);
            spin_unlock_irqrestore(&unixtable.lock, flags);
            return usk;
        }
    }
    spin_unlock_irqrestore(&unixtable.lock, flags);
    return NULL;
}

static struct unixsock *unix_lookup_peer(const struct sockaddr_storage *addr,
                                         socklen_t addrlen, int type)
{
    char name[UNIX_PATH_MAX + 1];
    struct path path = {0};
    struct inode *inode;
    struct unixsock *peer;
    int ret;

    ret = unix_parse_addr(addr, addrlen, name, NULL);
    if (ret)
        return ERR_PTR(ret);

    ret = vfs_lookup(AT_FDCWD, name, PATH_FOLLOW, &path);
    if (ret)
        return ERR_PTR(ret);

    inode = path.dentry->d_inode;
    if (!S_ISSOCK(inode->i_mode)) {
        path_put(&path);
        return ERR_PTR(-ECONNREFUSED);
    }

    peer = unixtable_lookup(inode);
    path_put(&path);
    if (!peer)
        return ERR_PTR(-ECONNREFUSED);

    if (peer->sk.type != type) {
        sock_put(&peer->sk);
        return ERR_PTR(-EPROTOTYPE);
    }
    return peer;
}

static struct unixsock *unix_peer_get(struct unixsock *usk)
{
    struct unixsock *peer;
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    peer = usk->peer;
    if (peer)
        sock_get(&peer->sk);
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    return peer;
}

static struct unixaddr *unix_addr_get(struct unixsock *usk)
{
    struct unixaddr *addr;
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    addr = unixaddr_get(usk->addr);
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    return addr;
}

static void unix_fill_addr(struct sockaddr_storage *out, socklen_t *outlen,
                           const struct unixaddr *addr)
{
    struct sockaddr_unix *sun = (struct sockaddr_unix *)out;

    memset(out, 0, sizeof(*out));
    if (addr) {
        memcpy(sun, &addr->name, addr->len);
        *outlen = addr->len;
    } else {
        sun->family = AF_UNIX;
        *outlen = offsetof(struct sockaddr_unix, path);
    }
}

static int unix_bind(struct sock *sk, const struct sockaddr_storage *addr,
                     socklen_t addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    char name[UNIX_PATH_MAX + 1];
    size_t len;
    struct unixaddr *uaddr __free(unixaddr) = NULL;
    struct path path = {0};
    unsigned long flags;
    int ret;

    ret = unix_parse_addr(addr, addrlen, name, &len);
    if (ret)
        return ret;

    uaddr = unixaddr_alloc(name, len, ALLOC_WAIT);
    if (!uaddr)
        return -ENOMEM;

    ret = mutex_lock_interruptible(&usk->ctl_lock);
    if (ret)
        return ret;

    if (usk->addr) {
        mutex_unlock(&usk->ctl_lock);
        return -EINVAL;
    }

    ret = vfs_mknod(AT_FDCWD, uaddr->name.path, S_IFSOCK | 0777, 0, &path);
    if (ret) {
        mutex_unlock(&usk->ctl_lock);
        return ret == -EEXIST ? -EADDRINUSE : ret;
    }

    usk->path = path;
    spin_lock_irqsave(&usk->wq.lock, flags);
    usk->addr = move(uaddr);
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    unixtable_insert(usk);

    mutex_unlock(&usk->ctl_lock);
    return 0;
}

static int unix_getsockname(struct sock *sk, struct sockaddr_storage *addr,
                            socklen_t *addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixaddr *uaddr __free(unixaddr) = unix_addr_get(usk);

    unix_fill_addr(addr, addrlen, uaddr);
    return 0;
}

static int unix_getpeername(struct sock *sk, struct sockaddr_storage *addr,
                            socklen_t *addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixsock *peer = unix_peer_get(usk);
    struct unixaddr *uaddr __free(unixaddr) = NULL;

    if (!peer)
        return -ENOTCONN;

    uaddr = unix_addr_get(peer);
    sock_put(&peer->sk);
    unix_fill_addr(addr, addrlen, uaddr);
    return 0;
}

static int unix_shutdown(struct sock *sk, int how)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixsock *peer = NULL;
    uint32_t local = 0;
    unsigned long flags;

    if (how == SHUT_RD || how == SHUT_RDWR)
        local |= UNIX_F_SHUT_RD;
    if (how == SHUT_WR || how == SHUT_RDWR)
        local |= UNIX_F_SHUT_WR;

    spin_lock_irqsave(&usk->wq.lock, flags);
    usk->flags |= local;
    if (sk->type == SOCK_STREAM && usk->peer) {
        peer = usk->peer;
        sock_get(&peer->sk);
    }
    wake_up_all_locked(&usk->wq);
    spin_unlock_irqrestore(&usk->wq.lock, flags);

    if (peer) {
        uint32_t remote = 0;

        if (local & UNIX_F_SHUT_RD)
            remote |= UNIX_F_SHUT_WR;
        if (local & UNIX_F_SHUT_WR)
            remote |= UNIX_F_SHUT_RD;

        spin_lock_irqsave(&peer->wq.lock, flags);
        peer->flags |= remote;
        wake_up_all_locked(&peer->wq);
        spin_unlock_irqrestore(&peer->wq.lock, flags);
        sock_put(&peer->sk);
    }

    return 0;
}

static void unix_abort_child(struct unixsock *child)
{
    LIST_HEAD(dropped);
    struct unixsock *peer;
    unsigned long flags;

    spin_lock_irqsave(&child->wq.lock, flags);
    child->state = UNIX_CLOSED;
    child->flags |= UNIX_F_SHUT_RD | UNIX_F_SHUT_WR;
    peer = child->peer;
    child->peer = NULL;
    unixqueue_splice(&child->rxq, &dropped);
    wake_up_all_locked(&child->wq);
    spin_unlock_irqrestore(&child->wq.lock, flags);

    unixmsg_free_list(&dropped);

    if (peer) {
        spin_lock_irqsave(&peer->wq.lock, flags);
        peer->flags |= UNIX_F_SHUT_RD | UNIX_F_SHUT_WR;
        store_relaxed(&peer->sk.err, ECONNRESET);
        wake_up_all_locked(&peer->wq);
        spin_unlock_irqrestore(&peer->wq.lock, flags);
        sock_put(&peer->sk);
    }
}

static void unix_close(struct sock *sk)
{
    struct unixsock *usk = to_unixsock(sk);
    LIST_HEAD(dropped);
    LIST_HEAD(pending);
    struct unixsock *peer;
    struct unixsock *child;
    struct unixsock *next;
    unsigned long flags;
    bool unread;

    unixtable_remove(usk);

    spin_lock_irqsave(&usk->wq.lock, flags);
    usk->state = UNIX_CLOSED;
    usk->flags |= UNIX_F_SHUT_RD | UNIX_F_SHUT_WR;
    peer = usk->peer;
    usk->peer = NULL;
    unread = !unixqueue_empty(&usk->rxq);
    unixqueue_splice(&usk->rxq, &dropped);
    list_splice_init(&usk->accept_queue, &pending);
    usk->accept_count = 0;
    wake_up_all_locked(&usk->wq);
    spin_unlock_irqrestore(&usk->wq.lock, flags);

    unixmsg_free_list(&dropped);

    if (peer) {
        if (sk->type == SOCK_STREAM) {
            spin_lock_irqsave(&peer->wq.lock, flags);
            peer->flags |= UNIX_F_SHUT_RD | UNIX_F_SHUT_WR;
            if (unread)
                store_relaxed(&peer->sk.err, ECONNRESET);
            wake_up_all_locked(&peer->wq);
            spin_unlock_irqrestore(&peer->wq.lock, flags);
        }
        sock_put(&peer->sk);
    }

    list_for_each_entry_safe (child, next, &pending, accept_node) {
        list_del_init(&child->accept_node);
        unix_abort_child(child);
        sock_put(&child->sk);
    }

    path_put(&usk->path);
}

static void unix_destroy(struct sock *sk)
{
    struct unixsock *usk = to_unixsock(sk);

    unixqueue_purge(&usk->rxq);
    path_put(&usk->path);
    unixaddr_put(usk->addr);
    kfree(usk);
}

static unsigned long unix_lock_pair(struct unixsock *a, struct unixsock *b)
{
    unsigned long flags;

    if ((uintptr_t)a < (uintptr_t)b) {
        spin_lock_irqsave(&a->wq.lock, flags);
        spin_lock(&b->wq.lock);
    } else {
        spin_lock_irqsave(&b->wq.lock, flags);
        spin_lock(&a->wq.lock);
    }
    return flags;
}

static void unix_unlock_pair(struct unixsock *a, struct unixsock *b,
                             unsigned long flags)
{
    if ((uintptr_t)a < (uintptr_t)b) {
        spin_unlock(&b->wq.lock);
        spin_unlock_irqrestore(&a->wq.lock, flags);
    } else {
        spin_unlock(&a->wq.lock);
        spin_unlock_irqrestore(&b->wq.lock, flags);
    }
}

static int unix_stream_listen(struct sock *sk, int backlog)
{
    struct unixsock *usk = to_unixsock(sk);
    unsigned long flags;
    int ret;

    ret = mutex_lock_interruptible(&usk->ctl_lock);
    if (ret)
        return ret;

    spin_lock_irqsave(&usk->wq.lock, flags);
    if ((usk->state != UNIX_UNCONNECTED && usk->state != UNIX_LISTEN) ||
        !usk->addr) {
        ret = -EINVAL;
    } else {
        usk->backlog = (uint32_t)MAX(backlog, 1);
        usk->state = UNIX_LISTEN;
        wake_up_all_locked(&usk->wq);
        ret = 0;
    }
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    mutex_unlock(&usk->ctl_lock);
    return ret;
}

static bool unix_listener_ready(const void *ctx)
{
    const struct unixsock *listener = ctx;

    return listener->state != UNIX_LISTEN ||
           (listener->flags & UNIX_F_SHUT_RD) ||
           listener->accept_count < listener->backlog;
}

static int unix_stream_connect(struct sock *sk,
                               const struct sockaddr_storage *addr,
                               socklen_t addrlen, unsigned int msg_flags)
{
    struct unixsock *usk = to_unixsock(sk);
    struct sock *lsk __free(sock) = NULL;
    struct sock *csk __free(sock) = NULL;
    struct unixsock *listener;
    struct unixsock *child;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->sndtimeo));
    unsigned long flags;
    int ret;

    ret = mutex_lock_interruptible(&usk->ctl_lock);
    if (ret)
        return ret;

    spin_lock_irqsave(&usk->wq.lock, flags);
    if (usk->state == UNIX_CONNECTED) {
        spin_unlock_irqrestore(&usk->wq.lock, flags);
        mutex_unlock(&usk->ctl_lock);
        return -EISCONN;
    }
    if (usk->state != UNIX_UNCONNECTED) {
        spin_unlock_irqrestore(&usk->wq.lock, flags);
        mutex_unlock(&usk->ctl_lock);
        return -EINVAL;
    }
    spin_unlock_irqrestore(&usk->wq.lock, flags);

    listener = unix_lookup_peer(addr, addrlen, SOCK_STREAM);
    if (IS_ERR(listener)) {
        mutex_unlock(&usk->ctl_lock);
        return PTR_ERR(listener);
    }
    lsk = &listener->sk;

    if (listener == usk) {
        mutex_unlock(&usk->ctl_lock);
        return -ECONNREFUSED;
    }

    csk = unixsock_create(SOCK_STREAM);
    if (IS_ERR(csk)) {
        ret = PTR_ERR(csk);
        csk = NULL;
        mutex_unlock(&usk->ctl_lock);
        return ret;
    }
    child = to_unixsock(csk);
    child->addr = unix_addr_get(listener);

    for (;;) {
        flags = unix_lock_pair(usk, listener);
        if (listener->state != UNIX_LISTEN ||
            (listener->flags & UNIX_F_SHUT_RD)) {
            unix_unlock_pair(usk, listener, flags);
            mutex_unlock(&usk->ctl_lock);
            return -ECONNREFUSED;
        }
        if (listener->accept_count < listener->backlog) {
            sock_get(&usk->sk);
            sock_get(&child->sk);
            child->peer = usk;
            child->state = UNIX_CONNECTED;
            usk->peer = child;
            usk->state = UNIX_CONNECTED;
            list_add_tail(&child->accept_node, &listener->accept_queue);
            listener->accept_count++;
            keep(csk);
            wake_up_all_locked(&listener->wq);
            wake_up_all_locked(&usk->wq);
            unix_unlock_pair(usk, listener, flags);
            mutex_unlock(&usk->ctl_lock);
            return 0;
        }
        unix_unlock_pair(usk, listener, flags);

        if (msg_flags & MSG_DONTWAIT) {
            mutex_unlock(&usk->ctl_lock);
            return -EAGAIN;
        }

        ret = sock_wait(&listener->wq, unix_listener_ready, listener, deadline);
        if (ret) {
            mutex_unlock(&usk->ctl_lock);
            return ret;
        }
    }
}

static bool unix_accept_ready(const void *ctx)
{
    const struct unixsock *usk = ctx;

    return usk->state != UNIX_LISTEN || !list_empty(&usk->accept_queue) ||
           (usk->flags & UNIX_F_SHUT_RD);
}

static struct sock *unix_stream_accept(struct sock *sk, unsigned int msg_flags,
                                       struct sockaddr_storage *addr,
                                       socklen_t *addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixsock *child = NULL;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->rcvtimeo));
    unsigned long flags;
    int ret;

    for (;;) {
        spin_lock_irqsave(&usk->wq.lock, flags);
        if (usk->state != UNIX_LISTEN) {
            spin_unlock_irqrestore(&usk->wq.lock, flags);
            return ERR_PTR(-EINVAL);
        }
        if (!list_empty(&usk->accept_queue)) {
            child = list_first_entry(&usk->accept_queue, struct unixsock,
                                     accept_node);
            list_del_init(&child->accept_node);
            usk->accept_count--;
            wake_up_all_locked(&usk->wq);
            spin_unlock_irqrestore(&usk->wq.lock, flags);
            break;
        }
        if (usk->flags & UNIX_F_SHUT_RD) {
            spin_unlock_irqrestore(&usk->wq.lock, flags);
            return ERR_PTR(-EINVAL);
        }
        if (msg_flags & MSG_DONTWAIT) {
            spin_unlock_irqrestore(&usk->wq.lock, flags);
            return ERR_PTR(-EAGAIN);
        }
        spin_unlock_irqrestore(&usk->wq.lock, flags);

        ret = sock_wait(&usk->wq, unix_accept_ready, usk, deadline);
        if (ret)
            return ERR_PTR(ret);
    }

    if (addr) {
        struct unixsock *peer = unix_peer_get(child);
        struct unixaddr *uaddr __free(unixaddr) = NULL;

        if (peer) {
            uaddr = unix_addr_get(peer);
            sock_put(&peer->sk);
        }
        unix_fill_addr(addr, addrlen, uaddr);
    }
    return &child->sk;
}

static bool unix_stream_send_ready(const void *ctx)
{
    const struct unixsock *peer = ctx;

    return peer->state == UNIX_CLOSED || (peer->flags & UNIX_F_SHUT_RD) ||
           peer->rxq.bytes < load_relaxed(&peer->sk.rcvbuf);
}

static ssize_t unix_stream_sendto(struct sock *sk, struct kiov *iov,
                                  unsigned int flags,
                                  const struct sockaddr_storage *addr,
                                  socklen_t addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    struct sock *psk __free(sock) = NULL;
    struct unixsock *peer;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->sndtimeo));
    size_t total = 0;
    unsigned long irqflags;
    bool shut_wr;

    (void)addrlen;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;

    spin_lock_irqsave(&usk->wq.lock, irqflags);
    peer = usk->peer;
    if (peer)
        sock_get(&peer->sk);
    shut_wr = (usk->flags & UNIX_F_SHUT_WR) != 0;
    spin_unlock_irqrestore(&usk->wq.lock, irqflags);
    if (peer)
        psk = &peer->sk;

    if (addr)
        return peer ? -EISCONN : -EOPNOTSUPP;
    if (!peer)
        return -ENOTCONN;

    if (shut_wr) {
        sock_sigpipe(flags);
        return -EPIPE;
    }

    if (!iov->count) {
        spin_lock_irqsave(&peer->wq.lock, irqflags);
        shut_wr = peer->state == UNIX_CLOSED || (peer->flags & UNIX_F_SHUT_RD);
        spin_unlock_irqrestore(&peer->wq.lock, irqflags);
        if (shut_wr) {
            sock_sigpipe(flags);
            return -EPIPE;
        }
        return 0;
    }

    while (iov->count) {
        struct unixmsg *msg;
        size_t space;
        size_t take;
        int ret;

        for (;;) {
            uint32_t limit = load_relaxed(&peer->sk.rcvbuf);

            spin_lock_irqsave(&peer->wq.lock, irqflags);
            if (peer->state == UNIX_CLOSED || (peer->flags & UNIX_F_SHUT_RD)) {
                spin_unlock_irqrestore(&peer->wq.lock, irqflags);
                if (total)
                    return (ssize_t)total;
                sock_sigpipe(flags);
                return -EPIPE;
            }
            if (peer->rxq.bytes < limit) {
                space = limit - peer->rxq.bytes;
                spin_unlock_irqrestore(&peer->wq.lock, irqflags);
                break;
            }
            spin_unlock_irqrestore(&peer->wq.lock, irqflags);

            if (flags & MSG_DONTWAIT)
                return total ? (ssize_t)total : -EAGAIN;

            ret = sock_wait(&peer->wq, unix_stream_send_ready, peer, deadline);
            if (ret)
                return total ? (ssize_t)total : ret;
        }

        take = MIN(iov->count, MIN(space, (size_t)UNIX_STREAM_CHUNK));
        msg = unixmsg_from_kiov(iov, take);
        if (IS_ERR(msg))
            return total ? (ssize_t)total : PTR_ERR(msg);

        spin_lock_irqsave(&peer->wq.lock, irqflags);
        if (peer->state == UNIX_CLOSED || (peer->flags & UNIX_F_SHUT_RD)) {
            spin_unlock_irqrestore(&peer->wq.lock, irqflags);
            unixmsg_free(msg);
            if (total)
                return (ssize_t)total;
            sock_sigpipe(flags);
            return -EPIPE;
        }
        unixqueue_push(&peer->rxq, msg);
        wake_up_all_locked(&peer->wq);
        spin_unlock_irqrestore(&peer->wq.lock, irqflags);
        total += take;
    }

    return (ssize_t)total;
}

static bool unix_stream_recv_ready(const void *ctx)
{
    const struct unixsock *usk = ctx;

    return !unixqueue_empty(&usk->rxq) || (usk->flags & UNIX_F_SHUT_RD) ||
           usk->state != UNIX_CONNECTED || load_relaxed(&usk->sk.err) != 0;
}

static ssize_t unix_stream_recvfrom(struct sock *sk, struct kiov *iov,
                                    unsigned int flags,
                                    struct sockaddr_storage *addr,
                                    socklen_t *addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixmsg *cur = NULL;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->rcvtimeo));
    size_t total = 0;
    unsigned long irqflags;
    ssize_t ret;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;
    if (addr && addrlen)
        *addrlen = 0;

    ret = mutex_lock_interruptible(&usk->recv_lock);
    if (ret)
        return ret;

    do {
        struct unixmsg *msg;
        struct unixmsg *done;
        size_t take;
        const uint8_t *src;

        spin_lock_irqsave(&usk->wq.lock, irqflags);
        if (usk->state != UNIX_CONNECTED) {
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            ret = total ? (ssize_t)total : -EINVAL;
            goto out;
        }

        if ((flags & MSG_PEEK) && cur)
            msg = (cur->node.next != &usk->rxq.head)
                      ? list_entry(cur->node.next, struct unixmsg, node)
                      : NULL;
        else
            msg = unixqueue_peek(&usk->rxq);

        if (msg) {
            if (!iov->count) {
                spin_unlock_irqrestore(&usk->wq.lock, irqflags);
                break;
            }
            take = MIN(iov->count, unixmsg_avail(msg));
            src = msg->data + msg->off;
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);

            if (copy_to_kiov(src, take, iov) != take) {
                ret = total ? (ssize_t)total : -EFAULT;
                goto out;
            }
            total += take;

            if (flags & MSG_PEEK) {
                cur = msg;
                continue;
            }

            spin_lock_irqsave(&usk->wq.lock, irqflags);
            done = unixqueue_consume(&usk->rxq, msg, take);
            wake_up_all_locked(&usk->wq);
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            unixmsg_free(done);
            continue;
        }

        if (total && ((flags & MSG_PEEK) || !(flags & MSG_WAITALL) ||
                      (usk->flags & UNIX_F_SHUT_RD))) {
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            break;
        }

        if (!total) {
            int err = xchg(&sk->err, 0);

            if (err) {
                spin_unlock_irqrestore(&usk->wq.lock, irqflags);
                ret = -err;
                goto out;
            }
            if (usk->flags & UNIX_F_SHUT_RD) {
                spin_unlock_irqrestore(&usk->wq.lock, irqflags);
                ret = 0;
                goto out;
            }
        }

        if (flags & MSG_DONTWAIT) {
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            ret = total ? (ssize_t)total : -EAGAIN;
            goto out;
        }
        spin_unlock_irqrestore(&usk->wq.lock, irqflags);

        ret = sock_wait(&usk->wq, unix_stream_recv_ready, usk, deadline);
        if (ret) {
            ret = total ? (ssize_t)total : ret;
            goto out;
        }
    } while (iov->count);

    ret = (ssize_t)total;
out:
    mutex_unlock(&usk->recv_lock);
    return ret;
}

static poll_t unix_stream_poll(struct sock *sk, struct poll_table *table)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixsock *peer = NULL;
    poll_t mask = 0;
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    if (table)
        poll_add(&usk->wq, table);

    if (usk->state == UNIX_LISTEN) {
        if (!list_empty(&usk->accept_queue))
            mask |= POLLIN;
        if (usk->flags & UNIX_F_SHUT_RD)
            mask |= POLLHUP | POLLIN;
        spin_unlock_irqrestore(&usk->wq.lock, flags);
        return mask;
    }

    if (load_relaxed(&sk->err))
        mask |= POLLERR;
    if ((usk->flags & (UNIX_F_SHUT_RD | UNIX_F_SHUT_WR)) ==
        (UNIX_F_SHUT_RD | UNIX_F_SHUT_WR))
        mask |= POLLHUP;
    if (!unixqueue_empty(&usk->rxq) || (usk->flags & UNIX_F_SHUT_RD))
        mask |= POLLIN;

    if (usk->state == UNIX_UNCONNECTED) {
        mask |= POLLHUP | POLLOUT;
    } else if (usk->flags & UNIX_F_SHUT_WR) {
        mask |= POLLOUT;
    } else if (usk->state == UNIX_CONNECTED && usk->peer) {
        peer = usk->peer;
        sock_get(&peer->sk);
    }
    spin_unlock_irqrestore(&usk->wq.lock, flags);

    if (peer) {
        spin_lock_irqsave(&peer->wq.lock, flags);
        if (table)
            poll_add(&peer->wq, table);
        if (peer->state == UNIX_CLOSED || (peer->flags & UNIX_F_SHUT_RD) ||
            peer->rxq.bytes < load_relaxed(&peer->sk.rcvbuf))
            mask |= POLLOUT;
        spin_unlock_irqrestore(&peer->wq.lock, flags);
        sock_put(&peer->sk);
    }

    return mask;
}

static const struct sock_operations unix_stream_ops = {
    .bind = unix_bind,
    .listen = unix_stream_listen,
    .accept = unix_stream_accept,
    .connect = unix_stream_connect,
    .getsockname = unix_getsockname,
    .getpeername = unix_getpeername,
    .sendto = unix_stream_sendto,
    .recvfrom = unix_stream_recvfrom,
    .shutdown = unix_shutdown,
    .poll = unix_stream_poll,
    .close = unix_close,
    .destroy = unix_destroy,
};

static int unix_dgram_connect(struct sock *sk,
                              const struct sockaddr_storage *addr,
                              socklen_t addrlen, unsigned int msg_flags)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixsock *peer = NULL;
    struct unixsock *old;
    unsigned long flags;
    int ret;

    (void)msg_flags;

    if (addrlen < sizeof(sa_family_t))
        return -EINVAL;

    ret = mutex_lock_interruptible(&usk->ctl_lock);
    if (ret)
        return ret;

    if (addr->family == AF_UNSPEC) {
        spin_lock_irqsave(&usk->wq.lock, flags);
        old = usk->peer;
        usk->peer = NULL;
        usk->state = UNIX_UNCONNECTED;
        wake_up_all_locked(&usk->wq);
        spin_unlock_irqrestore(&usk->wq.lock, flags);
        mutex_unlock(&usk->ctl_lock);
        if (old)
            sock_put(&old->sk);
        return 0;
    }

    peer = unix_lookup_peer(addr, addrlen, SOCK_DGRAM);
    if (IS_ERR(peer)) {
        mutex_unlock(&usk->ctl_lock);
        return PTR_ERR(peer);
    }

    if (peer != usk) {
        bool dead;

        spin_lock_irqsave(&peer->wq.lock, flags);
        dead = (peer->state == UNIX_CLOSED);
        spin_unlock_irqrestore(&peer->wq.lock, flags);
        if (dead) {
            mutex_unlock(&usk->ctl_lock);
            sock_put(&peer->sk);
            return -ECONNREFUSED;
        }
    }

    spin_lock_irqsave(&usk->wq.lock, flags);
    old = usk->peer;
    usk->peer = peer;
    usk->state = UNIX_CONNECTED;
    wake_up_all_locked(&usk->wq);
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    mutex_unlock(&usk->ctl_lock);

    if (old)
        sock_put(&old->sk);
    return 0;
}

static bool unix_dgram_has_space(const struct unixsock *peer, size_t len)
{
    if (!peer->rxq.count)
        return true;
    return peer->rxq.count < UNIX_DGRAM_MAX_QLEN &&
           peer->rxq.bytes + len <= load_relaxed(&peer->sk.rcvbuf);
}

struct unix_dgram_wait {
    const struct unixsock *peer;
    size_t len;
};

static bool unix_dgram_send_ready(const void *ctx)
{
    const struct unix_dgram_wait *w = ctx;
    const struct unixsock *peer = w->peer;

    return peer->state == UNIX_CLOSED || (peer->flags & UNIX_F_SHUT_RD) ||
           unix_dgram_has_space(peer, w->len);
}

static void unix_dgram_detach_peer(struct unixsock *usk, struct unixsock *peer)
{
    struct unixsock *old = NULL;
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    if (usk->peer == peer) {
        old = usk->peer;
        usk->peer = NULL;
        usk->state = UNIX_UNCONNECTED;
        wake_up_all_locked(&usk->wq);
    }
    spin_unlock_irqrestore(&usk->wq.lock, flags);

    if (old)
        sock_put(&old->sk);
}

static ssize_t unix_dgram_sendto(struct sock *sk, struct kiov *iov,
                                 unsigned int flags,
                                 const struct sockaddr_storage *addr,
                                 socklen_t addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    struct sock *psk __free(sock) = NULL;
    struct unixmsg *msg __free(unixmsg) = NULL;
    struct unixsock *peer = NULL;
    struct unixmsg *created;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->sndtimeo));
    size_t len = iov->count;
    unsigned long irqflags;
    bool shut_wr;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;
    if (len > load_relaxed(&sk->sndbuf))
        return -EMSGSIZE;

    spin_lock_irqsave(&usk->wq.lock, irqflags);
    shut_wr = (usk->flags & UNIX_F_SHUT_WR) != 0;
    if (!addr && usk->peer) {
        peer = usk->peer;
        sock_get(&peer->sk);
    }
    spin_unlock_irqrestore(&usk->wq.lock, irqflags);
    if (peer)
        psk = &peer->sk;

    if (shut_wr) {
        sock_sigpipe(flags);
        return -EPIPE;
    }

    if (addr) {
        peer = unix_lookup_peer(addr, addrlen, SOCK_DGRAM);
        if (IS_ERR(peer))
            return PTR_ERR(peer);
        psk = &peer->sk;
    } else if (!peer) {
        return -ENOTCONN;
    }

    created = unixmsg_from_kiov(iov, len);
    if (IS_ERR(created))
        return PTR_ERR(created);
    msg = created;
    msg->addr = unix_addr_get(usk);

    for (;;) {
        struct unix_dgram_wait wait = {.peer = peer, .len = len};
        int ret;

        spin_lock_irqsave(&peer->wq.lock, irqflags);
        if (peer->state == UNIX_CLOSED) {
            spin_unlock_irqrestore(&peer->wq.lock, irqflags);
            if (!addr)
                unix_dgram_detach_peer(usk, peer);
            return -ECONNREFUSED;
        }
        if (peer->flags & UNIX_F_SHUT_RD) {
            spin_unlock_irqrestore(&peer->wq.lock, irqflags);
            sock_sigpipe(flags);
            return -EPIPE;
        }
        if (unix_dgram_has_space(peer, len)) {
            unixqueue_push(&peer->rxq, move(msg));
            wake_up_all_locked(&peer->wq);
            spin_unlock_irqrestore(&peer->wq.lock, irqflags);
            return (ssize_t)len;
        }
        spin_unlock_irqrestore(&peer->wq.lock, irqflags);

        if ((flags & MSG_DONTWAIT) || peer == usk)
            return -EAGAIN;

        ret = sock_wait(&peer->wq, unix_dgram_send_ready, &wait, deadline);
        if (ret)
            return ret;

        spin_lock_irqsave(&usk->wq.lock, irqflags);
        shut_wr = (usk->flags & UNIX_F_SHUT_WR) != 0;
        spin_unlock_irqrestore(&usk->wq.lock, irqflags);
        if (shut_wr) {
            sock_sigpipe(flags);
            return -EPIPE;
        }
    }
}

static bool unix_dgram_recv_ready(const void *ctx)
{
    const struct unixsock *usk = ctx;

    return !unixqueue_empty(&usk->rxq) || (usk->flags & UNIX_F_SHUT_RD) ||
           load_relaxed(&usk->sk.err) != 0;
}

static ssize_t unix_dgram_recvfrom(struct sock *sk, struct kiov *iov,
                                   unsigned int flags,
                                   struct sockaddr_storage *addr,
                                   socklen_t *addrlen)
{
    struct unixsock *usk = to_unixsock(sk);
    struct unixmsg *msg = NULL;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->rcvtimeo));
    size_t full;
    size_t copy;
    unsigned long irqflags;
    ssize_t ret;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;

    ret = mutex_lock_interruptible(&usk->recv_lock);
    if (ret)
        return ret;

    for (;;) {
        spin_lock_irqsave(&usk->wq.lock, irqflags);
        msg = (flags & MSG_PEEK) ? unixqueue_peek(&usk->rxq)
                                 : unixqueue_pop(&usk->rxq);
        if (msg) {
            if (!(flags & MSG_PEEK))
                wake_up_all_locked(&usk->wq);
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            break;
        }

        ret = xchg(&sk->err, 0);
        if (ret) {
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            ret = -ret;
            goto out;
        }
        if (usk->flags & UNIX_F_SHUT_RD) {
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            ret = 0;
            goto out;
        }
        if (flags & MSG_DONTWAIT) {
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            ret = -EAGAIN;
            goto out;
        }
        spin_unlock_irqrestore(&usk->wq.lock, irqflags);

        ret = sock_wait(&usk->wq, unix_dgram_recv_ready, usk, deadline);
        if (ret)
            goto out;
    }

    full = msg->len;
    copy = MIN(iov->count, full);
    if (copy && copy_to_kiov(msg->data, copy, iov) != copy) {
        ret = -EFAULT;
        goto out_msg;
    }

    if (addr) {
        if (msg->addr)
            unix_fill_addr(addr, addrlen, msg->addr);
        else if (addrlen)
            *addrlen = 0;
    }

    ret = (flags & MSG_TRUNC) ? (ssize_t)full : (ssize_t)copy;
out_msg:
    if (!(flags & MSG_PEEK))
        unixmsg_free(msg);
out:
    mutex_unlock(&usk->recv_lock);
    return ret;
}

static poll_t unix_dgram_poll(struct sock *sk, struct poll_table *table)
{
    struct unixsock *usk = to_unixsock(sk);
    poll_t mask = 0;
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    if (table)
        poll_add(&usk->wq, table);

    if (load_relaxed(&sk->err))
        mask |= POLLERR;
    if ((usk->flags & (UNIX_F_SHUT_RD | UNIX_F_SHUT_WR)) ==
        (UNIX_F_SHUT_RD | UNIX_F_SHUT_WR))
        mask |= POLLHUP;
    if (!unixqueue_empty(&usk->rxq) || (usk->flags & UNIX_F_SHUT_RD))
        mask |= POLLIN;

    if ((usk->flags & UNIX_F_SHUT_WR) || usk->peer != usk ||
        unix_dgram_has_space(usk, 1))
        mask |= POLLOUT;
    spin_unlock_irqrestore(&usk->wq.lock, flags);

    return mask;
}

static const struct sock_operations unix_dgram_ops = {
    .bind = unix_bind,
    .connect = unix_dgram_connect,
    .getsockname = unix_getsockname,
    .getpeername = unix_getpeername,
    .sendto = unix_dgram_sendto,
    .recvfrom = unix_dgram_recvfrom,
    .shutdown = unix_shutdown,
    .poll = unix_dgram_poll,
    .close = unix_close,
    .destroy = unix_destroy,
};

struct sock *unixsock_create(int type)
{
    const struct sock_operations *ops;
    struct unixsock *usk;

    switch (type) {
    case SOCK_STREAM:
        ops = &unix_stream_ops;
        break;
    case SOCK_DGRAM:
        ops = &unix_dgram_ops;
        break;
    default:
        return ERR_PTR(-ESOCKTNOSUPPORT);
    }

    usk = kmalloc(sizeof(*usk), ALLOC_WAIT | ALLOC_ZERO);
    if (!usk)
        return ERR_PTR(-ENOMEM);

    sock_init(&usk->sk, ops, AF_UNIX, type, 0);
    mutex_init(&usk->ctl_lock);
    mutex_init(&usk->recv_lock);
    wait_queue_init(&usk->wq);
    INIT_HLIST_NODE(&usk->hash_node);
    usk->state = UNIX_UNCONNECTED;
    unixqueue_init(&usk->rxq);
    INIT_LIST_HEAD(&usk->accept_node);
    INIT_LIST_HEAD(&usk->accept_queue);
    return &usk->sk;
}

int unixsock_pair(int type, struct sock *pair[2])
{
    struct sock *a = unixsock_create(type);
    struct sock *b;
    struct unixsock *ua;
    struct unixsock *ub;

    if (IS_ERR(a))
        return PTR_ERR(a);

    b = unixsock_create(type);
    if (IS_ERR(b)) {
        sock_put(a);
        return PTR_ERR(b);
    }

    ua = to_unixsock(a);
    ub = to_unixsock(b);
    sock_get(a);
    sock_get(b);
    ua->peer = ub;
    ub->peer = ua;
    ua->state = UNIX_CONNECTED;
    ub->state = UNIX_CONNECTED;

    pair[0] = a;
    pair[1] = b;
    return 0;
}
