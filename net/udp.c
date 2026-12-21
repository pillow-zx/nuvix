#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/atomic.h>
#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/list.h>
#include <nuvix/math.h>
#include <nuvix/netdev.h>
#include <nuvix/preempt.h>
#include <nuvix/signal.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/time.h>
#include <nuvix/timer.h>
#include <nuvix/wait.h>

#include "icmp.h"
#include "inet.h"
#include "ipv4.h"
#include "route.h"
#include "sock.h"
#include "udp.h"

#define UDP_BCAST_BATCH 32U
#define UDP_PORT_MIN    49152U
#define UDP_PORT_MAX    65535U
#define UDP_PAYLOAD_MAX (0xffffU - IPV4_HLEN_MIN - sizeof(struct udphdr))

struct udpcb {
    __be32 src_ip;
    __be16 src_port;
};

static_assert(sizeof(struct udpcb) <= sizeof(((struct netbuff *)0)->cb),
              "udp_cb exceeds netbuff cb");

struct udpsock {
    struct sock sk;
    struct list_head node;
    struct wait_queue wq;
    struct list_head queue;
    size_t rx_bytes;
    __be32 local_ip;
    __be16 local_port;
    __be32 peer_ip;
    __be16 peer_port;
    bool bound_ip;
};

static inline struct udpsock *to_udpsock(struct sock *sk)
{
    return container_of(sk, struct udpsock, sk);
}

static struct {
    DECLARE_SPINLOCK(lock);
    struct list_head socks;
    uint16_t port;
} udptable = {
    .lock = SPINLOCK_INITIALIZER,
    .socks = LIST_INIT_HEAD(udptable.socks),
    .port = UDP_PORT_MIN,
};

static bool udp_port_conflict_locked(__be32 ip, __be16 port, bool reuse)
{
    struct udpsock *usk;

    list_for_each_entry (usk, &udptable.socks, node) {
        if (usk->local_port != port)
            continue;
        if (ip && usk->bound_ip && ip != usk->local_ip)
            continue;
        if (reuse && (load_relaxed(&usk->sk.flags) & SOCK_F_REUSEADDR))
            continue;
        return true;
    }
    return false;
}

static __be16 udp_alloc_port_locked(__be32 ip)
{
    unsigned int span = UDP_PORT_MAX - UDP_PORT_MIN + 1U;

    for (unsigned int i = 0; i < span; ++i) {
        uint16_t host = udptable.port++;
        __be16 port = htons(host);

        if (udptable.port < UDP_PORT_MIN)
            udptable.port = UDP_PORT_MIN;
        if (!udp_port_conflict_locked(ip, port, false))
            return port;
    }
    return 0;
}

static int udp_autobind(struct udpsock *usk)
{
    unsigned long flags;
    __be16 port;

    spin_lock_irqsave(&udptable.lock, flags);
    if (usk->local_port) {
        spin_unlock_irqrestore(&udptable.lock, flags);
        return 0;
    }

    port = udp_alloc_port_locked(0);
    if (!port) {
        spin_unlock_irqrestore(&udptable.lock, flags);
        return -EADDRINUSE;
    }

    usk->local_ip = 0;
    usk->local_port = port;
    sock_get(&usk->sk);
    list_add_tail(&usk->node, &udptable.socks);
    spin_unlock_irqrestore(&udptable.lock, flags);
    return 0;
}

static int udp_bind(struct sock *sk, const struct sockaddr_storage *addr,
                    socklen_t addrlen)
{
    struct udpsock *usk = to_udpsock(sk);
    const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;
    __be32 ip;
    __be16 port;
    unsigned long flags;

    if (addrlen < sizeof(*in))
        return -EINVAL;
    if (in->family != AF_INET)
        return -EAFNOSUPPORT;

    ip = in->addr;
    port = in->port;
    if (ip && !ipv4dev_find(ip))
        return -EADDRNOTAVAIL;

    spin_lock_irqsave(&udptable.lock, flags);
    if (usk->local_port) {
        spin_unlock_irqrestore(&udptable.lock, flags);
        return -EINVAL;
    }

    if (!port) {
        port = udp_alloc_port_locked(ip);
        if (!port) {
            spin_unlock_irqrestore(&udptable.lock, flags);
            return -EADDRINUSE;
        }
    } else if (udp_port_conflict_locked(
                   ip, port,
                   (load_relaxed(&sk->flags) & SOCK_F_REUSEADDR) != 0)) {
        spin_unlock_irqrestore(&udptable.lock, flags);
        return -EADDRINUSE;
    }

    usk->local_ip = ip;
    usk->local_port = port;
    usk->bound_ip = (ip != 0);
    sock_get(sk);
    list_add_tail(&usk->node, &udptable.socks);
    spin_unlock_irqrestore(&udptable.lock, flags);
    return 0;
}

static int udp_connect(struct sock *sk, const struct sockaddr_storage *addr,
                       socklen_t addrlen)
{
    struct udpsock *usk = to_udpsock(sk);
    const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;
    struct routeresult rt;
    __be32 dst_ip;
    unsigned long flags;
    int ret;

    if (addrlen < sizeof(sa_family_t))
        return -EINVAL;

    if (addr->family == AF_UNSPEC) {
        spin_lock_irqsave(&udptable.lock, flags);
        usk->peer_ip = 0;
        usk->peer_port = 0;
        if (!usk->bound_ip)
            usk->local_ip = 0;
        spin_unlock_irqrestore(&udptable.lock, flags);
        return 0;
    }

    if (addr->family != AF_INET)
        return -EAFNOSUPPORT;
    if (addrlen < sizeof(*in))
        return -EINVAL;

    if (!in->port)
        return -EINVAL;
    dst_ip = in->addr ? in->addr : IPV4_LOOPBACK;

    ret = route_lookup(dst_ip, &rt);
    if (ret)
        return ret;
    if (rt.type == RT_BROADCAST &&
        !(load_relaxed(&sk->flags) & SOCK_F_BROADCAST))
        return -EACCES;

    spin_lock_irqsave(&udptable.lock, flags);
    if (usk->bound_ip && ipv4_is_loopback(usk->local_ip) &&
        !(READ_ONCE(rt.dev->flags) & IFF_LOOPBACK)) {
        spin_unlock_irqrestore(&udptable.lock, flags);
        return -EINVAL;
    }
    if (!usk->local_port) {
        __be16 port = udp_alloc_port_locked(rt.src);

        if (!port) {
            spin_unlock_irqrestore(&udptable.lock, flags);
            return -EADDRINUSE;
        }
        usk->local_ip = rt.src;
        usk->local_port = port;
        sock_get(sk);
        list_add_tail(&usk->node, &udptable.socks);
    } else if (!usk->bound_ip) {
        usk->local_ip = rt.src;
    }
    usk->peer_ip = dst_ip;
    usk->peer_port = in->port;
    spin_unlock_irqrestore(&udptable.lock, flags);
    return 0;
}

static int udp_getsockname(struct sock *sk, struct sockaddr_storage *addr,
                           socklen_t *addrlen)
{
    struct udpsock *usk = to_udpsock(sk);
    struct sockaddr_ipv4 *in = (struct sockaddr_ipv4 *)addr;
    unsigned long flags;

    memset(in, 0, sizeof(*in));
    spin_lock_irqsave(&udptable.lock, flags);
    in->family = AF_INET;
    in->port = usk->local_port;
    in->addr = usk->local_ip;
    spin_unlock_irqrestore(&udptable.lock, flags);
    *addrlen = sizeof(*in);
    return 0;
}

static int udp_getpeername(struct sock *sk, struct sockaddr_storage *addr,
                           socklen_t *addrlen)
{
    struct udpsock *usk = to_udpsock(sk);
    struct sockaddr_ipv4 *in = (struct sockaddr_ipv4 *)addr;
    unsigned long flags;
    __be16 port;

    memset(in, 0, sizeof(*in));
    spin_lock_irqsave(&udptable.lock, flags);
    port = usk->peer_port;
    in->family = AF_INET;
    in->port = port;
    in->addr = usk->peer_ip;
    spin_unlock_irqrestore(&udptable.lock, flags);
    if (port)
        *addrlen = sizeof(*in);
    return port ? 0 : -ENOTCONN;
}

static ssize_t udp_sendto(struct sock *sk, struct kiov *iov, unsigned int flags,
                          const struct sockaddr_storage *addr,
                          socklen_t addrlen)
{
    struct udpsock *usk = to_udpsock(sk);
    struct routeresult rt;
    struct netbuff *nb;
    struct udphdr *hdr;
    size_t len = iov->count;
    size_t ulen;
    unsigned long irqflags;
    __be32 src_ip;
    __be16 src_port;
    __be32 dst_ip;
    __be16 dst_port;
    __be16 csum;
    int ret;

    (void)flags;

    if (len > UDP_PAYLOAD_MAX)
        return -EMSGSIZE;

    if (addr) {
        const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;

        if (addrlen < sizeof(*in))
            return -EINVAL;
        if (in->family != AF_INET)
            return -EAFNOSUPPORT;
        dst_ip = in->addr;
        dst_port = in->port;
    } else {
        spin_lock_irqsave(&udptable.lock, irqflags);
        dst_ip = usk->peer_ip;
        dst_port = usk->peer_port;
        spin_unlock_irqrestore(&udptable.lock, irqflags);
        if (!dst_port)
            return -EDESTADDRREQ;
    }

    if (!dst_port)
        return -EINVAL;
    if (!dst_ip)
        dst_ip = IPV4_LOOPBACK;

    ret = route_lookup(dst_ip, &rt);
    if (ret)
        return ret;
    if (rt.type == RT_BROADCAST &&
        !(load_relaxed(&sk->flags) & SOCK_F_BROADCAST))
        return -EACCES;

    ulen = sizeof(*hdr) + len;
    if (IPV4_HLEN_MIN + ulen > READ_ONCE(rt.dev->mtu))
        return -EMSGSIZE;

    ret = udp_autobind(usk);
    if (ret)
        return ret;

    spin_lock_irqsave(&udptable.lock, irqflags);
    src_ip = usk->local_ip ? usk->local_ip : rt.src;
    src_port = usk->local_port;
    spin_unlock_irqrestore(&udptable.lock, irqflags);

    nb = netbuff_alloc(ETH_HLEN + IPV4_HLEN_MIN + ulen, ALLOC_WAIT);
    if (!nb)
        return -ENOMEM;

    netbuff_reserve(nb, ETH_HLEN + IPV4_HLEN_MIN);
    hdr = netbuff_put(nb, ulen);

    if (len && copy_from_kiov((uint8_t *)hdr + sizeof(*hdr), len, iov) != len) {
        netbuff_free(nb);
        return -EFAULT;
    }

    hdr->src = src_port;
    hdr->dst = dst_port;
    hdr->len = htons(ulen);
    hdr->csum = 0;
    csum = inet_cksum_pseudo(src_ip, dst_ip, IPPROTO_UDP, hdr, ulen);
    hdr->csum = csum ? csum : htons(0xffffU);

    ret = ipv4_xmit(nb, &rt, src_ip, dst_ip, IPPROTO_UDP);
    if (ret)
        return ret;
    return len;
}

struct udp_waiter {
    struct timer timer;
    struct task *task;
};

static void udp_wait_timeout(struct timer *timer)
{
    struct udp_waiter *w = container_of(timer, struct udp_waiter, timer);

    sched_wake(w->task);
}

static int udp_wait(struct udpsock *usk, uint64_t deadline)
{
    struct udp_waiter waiter;
    struct wait_entry entry;
    unsigned long flags;
    int ret = 0;

    if (deadline == UINT64_MAX)
        return wait_event_interruptible(&usk->wq, !list_empty(&usk->queue));

    might_sleep();
    waiter.task = current;
    timer_init(&waiter.timer, current_cpu_id(), udp_wait_timeout);
    timer_start(&waiter.timer, deadline);
    wait_entry_init(&entry);

    for (;;) {
        preempt_disable();
        spin_lock_irqsave(&usk->wq.lock, flags);
        finish_wait_locked(&usk->wq, &entry);
        prepare_to_wait_locked(&usk->wq, &entry, TASK_INTERRUPTIBLE);
        if (!list_empty(&usk->queue)) {
            finish_wait_locked(&usk->wq, &entry);
            break;
        }
        if (signal_pending_state(TASK_INTERRUPTIBLE, current)) {
            finish_wait_locked(&usk->wq, &entry);
            ret = -EINTR;
            break;
        }
        if (time_read() >= deadline) {
            finish_wait_locked(&usk->wq, &entry);
            ret = -EAGAIN;
            break;
        }
        spin_unlock_irqrestore(&usk->wq.lock, flags);
        sched_park();
    }
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    preempt_enable();
    timer_cancel_sync(&waiter.timer);
    return ret;
}

static ssize_t udp_recvfrom(struct sock *sk, struct kiov *iov,
                            unsigned int flags, struct sockaddr_storage *addr,
                            socklen_t *addrlen)
{
    struct udpsock *usk = to_udpsock(sk);
    struct netbuff *nb = NULL;
    struct udpcb *cb;
    uint64_t rcvtimeo = load_relaxed(&sk->rcvtimeo);
    uint64_t deadline = UINT64_MAX;
    unsigned long irqflags;
    size_t full;
    size_t copy;
    int ret;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;
    if (rcvtimeo && check_add_overflow(time_read(), rcvtimeo, &deadline))
        deadline = UINT64_MAX;

    for (;;) {
        spin_lock_irqsave(&usk->wq.lock, irqflags);
        if (!list_empty(&usk->queue)) {
            nb = list_first_entry(&usk->queue, struct netbuff, node);
            if (flags & MSG_PEEK) {
                nb = netbuff_copy(nb, ALLOC_NOWAIT);
                spin_unlock_irqrestore(&usk->wq.lock, irqflags);
                if (!nb)
                    return -ENOMEM;
            } else {
                list_del_init(&nb->node);
                usk->rx_bytes -= sizeof(*nb) + netbuff_len(nb);
                spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            }
            break;
        }
        if (flags & MSG_DONTWAIT) {
            spin_unlock_irqrestore(&usk->wq.lock, irqflags);
            return -EAGAIN;
        }
        spin_unlock_irqrestore(&usk->wq.lock, irqflags);

        ret = udp_wait(usk, deadline);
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
        struct sockaddr_ipv4 *in = (struct sockaddr_ipv4 *)addr;

        cb = (struct udpcb *)nb->cb;
        memset(in, 0, sizeof(*in));
        in->family = AF_INET;
        in->port = cb->src_port;
        in->addr = cb->src_ip;
        if (addrlen)
            *addrlen = sizeof(*in);
    }

    netbuff_free(nb);
    return (flags & MSG_TRUNC) ? full : copy;
}

static poll_t udp_poll(struct sock *sk, struct poll_table *table)
{
    struct udpsock *usk = to_udpsock(sk);
    poll_t mask = POLLOUT;
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    if (table)
        poll_add(&usk->wq, table);
    if (!list_empty(&usk->queue))
        mask |= POLLIN;
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    return mask;
}

static void udp_drain(struct udpsock *usk)
{
    LIST_HEAD(dropped);
    struct netbuff *nb;
    struct netbuff *tmp;
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    list_splice_init(&usk->queue, &dropped);
    usk->rx_bytes = 0;
    spin_unlock_irqrestore(&usk->wq.lock, flags);

    list_for_each_entry_safe (nb, tmp, &dropped, node) {
        list_del_init(&nb->node);
        netbuff_free(nb);
    }
}

static void udp_close(struct sock *sk)
{
    struct udpsock *usk = to_udpsock(sk);
    unsigned long flags;
    bool unlinked = false;

    spin_lock_irqsave(&udptable.lock, flags);
    if (!list_empty(&usk->node)) {
        list_del_init(&usk->node);
        unlinked = true;
    }
    spin_unlock_irqrestore(&udptable.lock, flags);

    udp_drain(usk);
    if (unlinked)
        sock_put(sk);
}

static void udp_destroy(struct sock *sk)
{
    struct udpsock *usk = to_udpsock(sk);

    udp_drain(usk);
    kfree(usk);
}

static const struct sock_operations udpsock_operations = {
    .bind = udp_bind,
    .connect = udp_connect,
    .getsockname = udp_getsockname,
    .getpeername = udp_getpeername,
    .sendto = udp_sendto,
    .recvfrom = udp_recvfrom,
    .poll = udp_poll,
    .close = udp_close,
    .destroy = udp_destroy,
};

struct sock *udpsock_create(void)
{
    struct udpsock *usk = kmalloc(sizeof(*usk), ALLOC_WAIT | ALLOC_ZERO);

    if (!usk)
        return NULL;
    sock_init(&usk->sk, &udpsock_operations, AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    INIT_LIST_HEAD(&usk->node);
    wait_queue_init(&usk->wq);
    INIT_LIST_HEAD(&usk->queue);
    return &usk->sk;
}

static struct udpsock *udp_lookup(__be32 src, __be16 sport, __be32 dst,
                                  __be16 dport)
{
    struct udpsock *usk;
    struct udpsock *best = NULL;
    int best_score = -1;
    unsigned long flags;

    spin_lock_irqsave(&udptable.lock, flags);
    list_for_each_entry (usk, &udptable.socks, node) {
        int score = 0;

        if (usk->local_port != dport)
            continue;
        if (usk->local_ip) {
            if (usk->local_ip != dst)
                continue;
            score += 2;
        }
        if (usk->peer_port) {
            if (usk->peer_ip != src || usk->peer_port != sport)
                continue;
            score += 4;
        }
        if (score > best_score) {
            best_score = score;
            best = usk;
        }
    }
    if (best)
        sock_get(&best->sk);
    spin_unlock_irqrestore(&udptable.lock, flags);
    return best;
}

static int udp_enqueue(struct udpsock *usk, struct netbuff *nb)
{
    size_t charge = sizeof(*nb) + netbuff_len(nb);
    uint32_t limit = load_relaxed(&usk->sk.rcvbuf);
    unsigned long flags;

    spin_lock_irqsave(&usk->wq.lock, flags);
    if (usk->rx_bytes && usk->rx_bytes + charge > limit) {
        spin_unlock_irqrestore(&usk->wq.lock, flags);
        return -ENOBUFS;
    }
    list_add_tail(&nb->node, &usk->queue);
    usk->rx_bytes += charge;
    wake_up_all_locked(&usk->wq);
    spin_unlock_irqrestore(&usk->wq.lock, flags);
    return 0;
}

static void udp_rcv_bcast(struct netbuff *nb, __be32 src, __be16 sport,
                          __be32 dst, __be16 dport)
{
    struct udpsock *targets[UDP_BCAST_BATCH];
    struct udpsock *usk;
    unsigned int count = 0;
    unsigned long flags;

    spin_lock_irqsave(&udptable.lock, flags);
    list_for_each_entry (usk, &udptable.socks, node) {
        if (usk->local_port != dport)
            continue;
        if (usk->local_ip && usk->local_ip != dst)
            continue;
        if (usk->peer_port && (usk->peer_ip != src || usk->peer_port != sport))
            continue;
        if (count >= UDP_BCAST_BATCH)
            break;
        sock_get(&usk->sk);
        targets[count++] = usk;
    }
    spin_unlock_irqrestore(&udptable.lock, flags);

    for (unsigned int i = 0; i < count; ++i) {
        struct netbuff *pkt;

        if (i + 1 < count) {
            pkt = netbuff_copy(nb, ALLOC_NOWAIT);
            if (!pkt) {
                sock_put(&targets[i]->sk);
                continue;
            }
        } else {
            pkt = nb;
            nb = NULL;
        }
        if (udp_enqueue(targets[i], pkt) != 0)
            netbuff_free(pkt);
        sock_put(&targets[i]->sk);
    }

    if (nb)
        netbuff_free(nb);
}

void udp_rcv(struct netbuff *nb, const struct ipv4hdr *oip, size_t olen)
{
    struct netbuff *nbuff __free(netbuff) = nb;
    const struct udphdr *hdr;
    struct udpsock *usk;
    struct udpcb *cb;
    uint16_t ulen;
    __be32 src = oip->src;
    __be32 dst = oip->dst;
    __be16 sport;
    __be16 dport;

    if (netbuff_len(nbuff) < sizeof(*hdr))
        return;

    hdr = (const struct udphdr *)nbuff->data;
    ulen = ntohs(hdr->len);
    if (ulen < sizeof(*hdr) || ulen > netbuff_len(nbuff))
        return;

    netbuff_trim(nbuff, ulen);
    if (hdr->csum != 0 &&
        inet_cksum_pseudo(src, dst, IPPROTO_UDP, hdr, ulen) != 0)
        return;

    sport = hdr->src;
    dport = hdr->dst;
    netbuff_pull(nbuff, sizeof(*hdr));

    cb = (struct udpcb *)nbuff->cb;
    cb->src_ip = src;
    cb->src_port = sport;

    if (nbuff->pkt_type == NETBUFF_PKT_BROADCAST) {
        udp_rcv_bcast(nbuff, src, sport, dst, dport);
        keep(nbuff);
        return;
    }

    usk = udp_lookup(src, sport, dst, dport);
    if (!usk) {
        icmp_unreach(nbuff, oip, olen, ICMP_PORT_UNREACH);
        return;
    }

    if (udp_enqueue(usk, nbuff) == 0)
        keep(nbuff);
    sock_put(&usk->sk);
}
