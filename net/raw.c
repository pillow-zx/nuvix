#include <nuvix/alloc.h>
#include <nuvix/atomic.h>
#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/list.h>
#include <nuvix/math.h>
#include <nuvix/netdev.h>
#include <nuvix/spinlock.h>
#include <nuvix/wait.h>

#include "ipv4.h"
#include "raw.h"
#include "route.h"
#include "sock.h"

#define RAW_PAYLOAD_MAX (0xffffU - IPV4_HLEN_MIN)

struct rawsock {
    struct sock sk;
    struct list_head node;
    struct wait_queue wq;
    struct list_head queue;
    size_t rx_bytes;
    __be32 local_ip;
    __be32 peer_ip;
    bool bound_ip;
};

static inline struct rawsock *to_rawsock(struct sock *sk)
{
    return container_of(sk, struct rawsock, sk);
}

static struct {
    DECLARE_SPINLOCK(lock);
    struct list_head socks;
} rawtable = {
    .lock = SPINLOCK_INITIALIZER,
    .socks = LIST_INIT_HEAD(rawtable.socks),
};

static int raw_bind(struct sock *sk, const struct sockaddr_storage *addr,
                    socklen_t addrlen)
{
    struct rawsock *rsk = to_rawsock(sk);
    const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;
    __be32 ip;
    unsigned long flags;

    if (addrlen < sizeof(*in))
        return -EINVAL;
    if (in->family != AF_INET)
        return -EAFNOSUPPORT;

    ip = in->addr;
    if (ip && !ipv4dev_find(ip))
        return -EADDRNOTAVAIL;

    spin_lock_irqsave(&rawtable.lock, flags);
    if (rsk->peer_ip) {
        spin_unlock_irqrestore(&rawtable.lock, flags);
        return -EINVAL;
    }
    rsk->local_ip = ip;
    rsk->bound_ip = (ip != 0);
    spin_unlock_irqrestore(&rawtable.lock, flags);
    return 0;
}

static int raw_connect(struct sock *sk, const struct sockaddr_storage *addr,
                       socklen_t addrlen, unsigned int msg_flags)
{
    struct rawsock *rsk = to_rawsock(sk);
    const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;
    struct routeresult rt;
    __be32 dst_ip;
    unsigned long flags;
    int ret;

    (void)msg_flags;

    if (addrlen < sizeof(sa_family_t))
        return -EINVAL;

    if (addr->family == AF_UNSPEC) {
        spin_lock_irqsave(&rawtable.lock, flags);
        rsk->peer_ip = 0;
        if (!rsk->bound_ip)
            rsk->local_ip = 0;
        spin_unlock_irqrestore(&rawtable.lock, flags);
        return 0;
    }

    if (addr->family != AF_INET)
        return -EAFNOSUPPORT;
    if (addrlen < sizeof(*in))
        return -EINVAL;

    dst_ip = in->addr ? in->addr : IPV4_LOOPBACK;

    ret = route_lookup(dst_ip, &rt);
    if (ret)
        return ret;
    if (rt.type == RT_BROADCAST &&
        !(load_relaxed(&sk->flags) & SOCK_F_BROADCAST))
        return -EACCES;

    spin_lock_irqsave(&rawtable.lock, flags);
    if (rsk->bound_ip && ipv4_is_loopback(rsk->local_ip) &&
        !(READ_ONCE(rt.dev->flags) & IFF_LOOPBACK)) {
        spin_unlock_irqrestore(&rawtable.lock, flags);
        return -EINVAL;
    }
    if (!rsk->bound_ip)
        rsk->local_ip = rt.src;
    rsk->peer_ip = dst_ip;
    spin_unlock_irqrestore(&rawtable.lock, flags);
    return 0;
}

static int raw_getsockname(struct sock *sk, struct sockaddr_storage *addr,
                           socklen_t *addrlen)
{
    struct rawsock *rsk = to_rawsock(sk);
    unsigned long flags;
    __be32 ip;

    spin_lock_irqsave(&rawtable.lock, flags);
    ip = rsk->local_ip;
    spin_unlock_irqrestore(&rawtable.lock, flags);
    sock_addr_set(addr, addrlen, ip, 0);
    return 0;
}

static int raw_getpeername(struct sock *sk, struct sockaddr_storage *addr,
                           socklen_t *addrlen)
{
    struct rawsock *rsk = to_rawsock(sk);
    unsigned long flags;
    __be32 ip;

    spin_lock_irqsave(&rawtable.lock, flags);
    ip = rsk->peer_ip;
    spin_unlock_irqrestore(&rawtable.lock, flags);
    if (!ip)
        return -ENOTCONN;
    sock_addr_set(addr, addrlen, ip, 0);
    return 0;
}

static ssize_t raw_sendto(struct sock *sk, struct kiov *iov, unsigned int flags,
                          const struct sockaddr_storage *addr,
                          socklen_t addrlen)
{
    struct rawsock *rsk = to_rawsock(sk);
    struct routeresult rt;
    struct netbuff *nb;
    uint8_t *payload;
    size_t len = iov->count;
    unsigned long irqflags;
    __be32 src_ip;
    __be32 dst_ip;
    int ret;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;

    if (len > RAW_PAYLOAD_MAX)
        return -EMSGSIZE;

    if (addr) {
        const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;

        if (addrlen < sizeof(*in))
            return -EINVAL;
        if (in->family != AF_INET)
            return -EAFNOSUPPORT;
        dst_ip = in->addr;
    } else {
        spin_lock_irqsave(&rawtable.lock, irqflags);
        dst_ip = rsk->peer_ip;
        spin_unlock_irqrestore(&rawtable.lock, irqflags);
        if (!dst_ip)
            return -EDESTADDRREQ;
    }

    if (!dst_ip)
        dst_ip = IPV4_LOOPBACK;

    ret = route_lookup(dst_ip, &rt);
    if (ret)
        return ret;
    if (rt.type == RT_BROADCAST &&
        !(load_relaxed(&sk->flags) & SOCK_F_BROADCAST))
        return -EACCES;
    if (IPV4_HLEN_MIN + len > READ_ONCE(rt.dev->mtu))
        return -EMSGSIZE;

    spin_lock_irqsave(&rawtable.lock, irqflags);
    src_ip = rsk->local_ip ? rsk->local_ip : rt.src;
    spin_unlock_irqrestore(&rawtable.lock, irqflags);

    nb = netbuff_alloc(NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN + len,
                       ALLOC_WAIT);
    if (!nb)
        return -ENOMEM;

    netbuff_reserve(nb, NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN);
    payload = netbuff_put(nb, len);
    if (len && copy_from_kiov(payload, len, iov) != len) {
        netbuff_free(nb);
        return -EFAULT;
    }

    ret = ipv4_xmit(nb, &rt, src_ip, dst_ip, (uint8_t)sk->proto);
    if (ret)
        return ret;
    return len;
}

static bool raw_recv_ready(const void *ctx)
{
    const struct rawsock *rsk = ctx;

    return !list_empty(&rsk->queue);
}

static ssize_t raw_recvfrom(struct sock *sk, struct kiov *iov,
                            unsigned int flags, struct sockaddr_storage *addr,
                            socklen_t *addrlen)
{
    struct rawsock *rsk = to_rawsock(sk);
    struct netbuff *nb = NULL;
    const struct ipv4hdr *ip;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->rcvtimeo));
    unsigned long irqflags;
    size_t full;
    size_t copy;
    int ret;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;

    for (;;) {
        spin_lock_irqsave(&rsk->wq.lock, irqflags);
        if (!list_empty(&rsk->queue)) {
            nb = list_first_entry(&rsk->queue, struct netbuff, node);
            if (flags & MSG_PEEK) {
                nb = netbuff_get(nb);
                spin_unlock_irqrestore(&rsk->wq.lock, irqflags);
            } else {
                list_del_init(&nb->node);
                rsk->rx_bytes -= ksize(nb);
                spin_unlock_irqrestore(&rsk->wq.lock, irqflags);
            }
            break;
        }
        if (flags & MSG_DONTWAIT) {
            spin_unlock_irqrestore(&rsk->wq.lock, irqflags);
            return -EAGAIN;
        }
        spin_unlock_irqrestore(&rsk->wq.lock, irqflags);

        ret = sock_wait(&rsk->wq, raw_recv_ready, rsk, deadline);
        if (ret)
            return ret;
    }

    full = netbuff_len(nb);
    copy = MIN(full, iov->count);
    if (copy && copy_to_kiov(nb->data, copy, iov) != copy) {
        netbuff_free(nb);
        return -EFAULT;
    }

    if (addr) {
        ip = (const struct ipv4hdr *)nb->data;
        sock_addr_set(addr, addrlen, ip->src, 0);
    }

    netbuff_free(nb);
    return (flags & MSG_TRUNC) ? full : copy;
}

static poll_t raw_poll(struct sock *sk, struct poll_table *table)
{
    struct rawsock *rsk = to_rawsock(sk);
    poll_t mask = POLLOUT;
    unsigned long flags;

    spin_lock_irqsave(&rsk->wq.lock, flags);
    if (table)
        poll_add(&rsk->wq, table);
    if (!list_empty(&rsk->queue))
        mask |= POLLIN;
    spin_unlock_irqrestore(&rsk->wq.lock, flags);
    return mask;
}

static void raw_drain(struct rawsock *rsk)
{
    LIST_HEAD(dropped);
    struct netbuff *nb;
    struct netbuff *tmp;
    unsigned long flags;

    spin_lock_irqsave(&rsk->wq.lock, flags);
    list_splice_init(&rsk->queue, &dropped);
    rsk->rx_bytes = 0;
    spin_unlock_irqrestore(&rsk->wq.lock, flags);

    list_for_each_entry_safe (nb, tmp, &dropped, node) {
        list_del_init(&nb->node);
        netbuff_free(nb);
    }
}

static void raw_close(struct sock *sk)
{
    struct rawsock *rsk = to_rawsock(sk);
    unsigned long flags;
    bool unlinked = false;

    spin_lock_irqsave(&rawtable.lock, flags);
    if (!list_empty(&rsk->node)) {
        list_del_init(&rsk->node);
        unlinked = true;
    }
    spin_unlock_irqrestore(&rawtable.lock, flags);

    raw_drain(rsk);
    if (unlinked)
        sock_put(sk);
}

static void raw_destroy(struct sock *sk)
{
    struct rawsock *rsk = to_rawsock(sk);

    raw_drain(rsk);
    kfree(rsk);
}

static const struct sock_operations rawsock_operations = {
    .bind = raw_bind,
    .connect = raw_connect,
    .getsockname = raw_getsockname,
    .getpeername = raw_getpeername,
    .sendto = raw_sendto,
    .recvfrom = raw_recvfrom,
    .poll = raw_poll,
    .close = raw_close,
    .destroy = raw_destroy,
};

struct sock *rawsock_create(uint8_t proto)
{
    struct rawsock *rsk = kmalloc(sizeof(*rsk), ALLOC_WAIT | ALLOC_ZERO);
    unsigned long flags;

    if (!rsk)
        return NULL;

    sock_init(&rsk->sk, &rawsock_operations, AF_INET, SOCK_RAW, proto);
    INIT_LIST_HEAD(&rsk->node);
    wait_queue_init(&rsk->wq);
    INIT_LIST_HEAD(&rsk->queue);

    spin_lock_irqsave(&rawtable.lock, flags);
    sock_get(&rsk->sk);
    list_add_tail(&rsk->node, &rawtable.socks);
    spin_unlock_irqrestore(&rawtable.lock, flags);
    return &rsk->sk;
}

static int raw_enqueue(struct rawsock *rsk, struct netbuff *nb)
{
    size_t charge = ksize(nb);
    uint32_t limit = load_relaxed(&rsk->sk.rcvbuf);
    unsigned long flags;

    spin_lock_irqsave(&rsk->wq.lock, flags);
    if (rsk->rx_bytes && rsk->rx_bytes + charge > limit) {
        spin_unlock_irqrestore(&rsk->wq.lock, flags);
        return -ENOBUFS;
    }
    list_add_tail(&nb->node, &rsk->queue);
    rsk->rx_bytes += charge;
    wake_up_all_locked(&rsk->wq);
    spin_unlock_irqrestore(&rsk->wq.lock, flags);
    return 0;
}

bool raw_rcv(const struct netbuff *nb, __be32 src, __be32 dst, uint8_t proto)
{
    struct rawsock *rsk;
    unsigned long flags;
    bool delivered = false;

    spin_lock_irqsave(&rawtable.lock, flags);
    list_for_each_entry (rsk, &rawtable.socks, node) {
        struct netbuff *pkt;

        if (rsk->sk.proto != proto)
            continue;
        if (rsk->local_ip && rsk->local_ip != dst)
            continue;
        if (rsk->peer_ip && rsk->peer_ip != src)
            continue;

        delivered = true;
        pkt = netbuff_copy(nb, ALLOC_NOWAIT);
        if (pkt && raw_enqueue(rsk, pkt) != 0)
            netbuff_free(pkt);
    }
    spin_unlock_irqrestore(&rawtable.lock, flags);
    return delivered;
}
