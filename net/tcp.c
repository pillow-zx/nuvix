#include <nuvix/alloc.h>
#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/random.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/time.h>

#include "inet.h"
#include "ipv4.h"
#include "route.h"
#include "tcp.h"

static const struct sock_operations tcp_sock_operations;

static struct {
    DECLARE_SPINLOCK(lock);
    struct list_head active;
    struct list_head listen;
    struct list_head bound;
    uint16_t port;
} tcptable = {
    .lock = SPINLOCK_INITIALIZER,
    .active = LIST_INIT_HEAD(tcptable.active),
    .listen = LIST_INIT_HEAD(tcptable.listen),
    .bound = LIST_INIT_HEAD(tcptable.bound),
    .port = TCP_PORT_MIN,
};

static bool tcp_list_conflict_locked(const struct list_head *list,
                                     const struct tcpsock *self, __be32 ip,
                                     __be16 port, bool reuse)
{
    struct tcpsock *tsk;

    list_for_each_entry (tsk, list, table_node) {
        if (tsk == self || tsk->local_port != port)
            continue;
        if (ip && tsk->local_ip && ip != tsk->local_ip)
            continue;
        if (reuse && (load_relaxed(&tsk->sk.flags) & SOCK_F_REUSEADDR) &&
            ip != tsk->local_ip)
            continue;
        return true;
    }
    return false;
}

static bool tcp_port_conflict_locked(const struct tcpsock *self, __be32 ip,
                                     __be16 port, bool reuse)
{
    struct tcpsock *tsk;

    if (tcp_list_conflict_locked(&tcptable.listen, self, ip, port, reuse) ||
        tcp_list_conflict_locked(&tcptable.bound, self, ip, port, reuse))
        return true;

    list_for_each_entry (tsk, &tcptable.active, table_node) {
        if (tsk == self || tsk->local_port != port)
            continue;
        if (ip && (READ_ONCE(tsk->tcp_flags) & TCP_F_BOUND_IP) &&
            ip != tsk->local_ip)
            continue;
        if (reuse && (READ_ONCE(tsk->state) == TCP_TIME_WAIT ||
                      (load_relaxed(&tsk->sk.flags) & SOCK_F_REUSEADDR)))
            continue;
        return true;
    }
    return false;
}

static __be16 tcp_port_alloc_locked(__be32 ip)
{
    unsigned int span = TCP_PORT_MAX - TCP_PORT_MIN + 1U;

    for (unsigned int i = 0; i < span; ++i) {
        uint16_t host = tcptable.port++;
        __be16 port = htons(host);

        if (tcptable.port < TCP_PORT_MIN)
            tcptable.port = TCP_PORT_MIN;
        if (!tcp_port_conflict_locked(NULL, ip, port, false))
            return port;
    }
    return 0;
}

static bool tcptable_exists_locked(const struct tcpsock *self, __be32 local_ip,
                                   __be16 local_port, __be32 peer_ip,
                                   __be16 peer_port)
{
    struct tcpsock *pos;

    list_for_each_entry (pos, &tcptable.active, table_node) {
        if (pos == self)
            continue;
        if (pos->local_port == local_port && pos->peer_port == peer_port &&
            pos->local_ip == local_ip && pos->peer_ip == peer_ip)
            return true;
    }
    return false;
}

bool tcptable_add(struct tcpsock *child, struct tcp_tx *tx)
{
    unsigned long tflags;
    unsigned long sflags;
    bool activated = false;

    spin_lock_irqsave(&tcptable.lock, tflags);
    if (tcptable_exists_locked(child, child->local_ip, child->local_port,
                               child->peer_ip, child->peer_port)) {
        spin_unlock_irqrestore(&tcptable.lock, tflags);
        return false;
    }

    spin_lock_irqsave(&child->wq.lock, sflags);
    if (child->state == TCP_SYN_RCVD && list_empty(&child->table_node)) {
        sock_get(&child->sk);
        list_add_tail(&child->table_node, &tcptable.active);
        tcp_xmit_ctrl(child, tx, child->send_unacked, TCP_SYN | TCP_ACK);
        tcp_tmr_set(child, TCP_TMR_RETRANS, child->rexmit_ticks);
        activated = true;
    }
    spin_unlock_irqrestore(&child->wq.lock, sflags);
    spin_unlock_irqrestore(&tcptable.lock, tflags);
    return activated;
}

void tcptable_del(struct tcpsock *tsk)
{
    unsigned long tflags;
    unsigned long sflags;
    bool drop = false;

    spin_lock_irqsave(&tcptable.lock, tflags);
    spin_lock_irqsave(&tsk->wq.lock, sflags);
    if (tsk->state == TCP_CLOSED && !list_empty(&tsk->table_node)) {
        list_del_init(&tsk->table_node);
        drop = true;
    }
    spin_unlock_irqrestore(&tsk->wq.lock, sflags);
    spin_unlock_irqrestore(&tcptable.lock, tflags);

    if (drop)
        sock_put(&tsk->sk);
}

struct tcpsock *tcptable_lookup(__be32 sip, __be16 sport, __be32 dip,
                                __be16 dport)
{
    struct tcpsock *tsk;
    struct tcpsock *wild = NULL;
    unsigned long flags;

    spin_lock_irqsave(&tcptable.lock, flags);
    list_for_each_entry (tsk, &tcptable.active, table_node) {
        if (tsk->local_port == dport && tsk->peer_port == sport &&
            tsk->local_ip == dip && tsk->peer_ip == sip) {
            sock_get(&tsk->sk);
            spin_unlock_irqrestore(&tcptable.lock, flags);
            return tsk;
        }
    }
    list_for_each_entry (tsk, &tcptable.listen, table_node) {
        if (tsk->local_port != dport)
            continue;
        if (tsk->local_ip == dip) {
            sock_get(&tsk->sk);
            spin_unlock_irqrestore(&tcptable.lock, flags);
            return tsk;
        }
        if (!tsk->local_ip && !wild)
            wild = tsk;
    }
    if (wild)
        sock_get(&wild->sk);
    spin_unlock_irqrestore(&tcptable.lock, flags);
    return wild;
}

static void tcp_reap_fn(struct work *work);

static struct {
    DECLARE_SPINLOCK(lock);
    struct list_head list;
    struct work work;
} tcpreaper = {
    .lock = SPINLOCK_INITIALIZER,
    .list = LIST_INIT_HEAD(tcpreaper.list),
    .work = WORK_INITIALIZER(tcpreaper.work, tcp_reap_fn),
};

static void tcp_reap_fn(struct work *work)
{
    struct list_head batch = LIST_INIT_HEAD(batch);
    struct tcpsock *tsk;
    struct tcpsock *next;
    unsigned long flags;

    (void)work;

    spin_lock_irqsave(&tcpreaper.lock, flags);
    list_splice_init(&tcpreaper.list, &batch);
    spin_unlock_irqrestore(&tcpreaper.lock, flags);

    list_for_each_entry_safe (tsk, next, &batch, reap_node) {
        list_del_init(&tsk->reap_node);
        workqueue_cancel_timeout(syswq, &tsk->timer);
        tcp_ooo_clear(tsk);
        tcp_ring_free(&tsk->send_buf);
        tcp_ring_free(&tsk->recv_buf);
        kfree(tsk);
    }
}

void tcp_sock_init(struct tcpsock *tsk)
{
    sock_init(&tsk->sk, &tcp_sock_operations, AF_INET, SOCK_STREAM,
              IPPROTO_TCP);
    tsk->sk.rcvbuf = TCP_RING_DEFAULT;
    tsk->sk.sndbuf = TCP_RING_DEFAULT;
    INIT_LIST_HEAD(&tsk->table_node);
    INIT_LIST_HEAD(&tsk->reap_node);
    wait_queue_init(&tsk->wq);
    INIT_LIST_HEAD(&tsk->reorder_queue);
    INIT_LIST_HEAD(&tsk->accept_node);
    INIT_LIST_HEAD(&tsk->syn_queue);
    INIT_LIST_HEAD(&tsk->accept_queue);
    workqueue_init_timeout(&tsk->timer, tcp_tmr_fn);
    tsk->mss = TCP_MSS_DEFAULT;
    tsk->rexmit_ticks = time_ticks_from_ms(TCP_RTO_INIT_MS);
    tsk->slow_start_thresh = 65535U;
}

void tcp_conn_init(struct tcpsock *tsk, uint32_t init_seq, uint16_t mss,
                   enum tcp_state state)
{
    tcp_ooo_clear(tsk);
    store_relaxed(&tsk->sk.err, 0);

    tsk->state = state;
    tsk->mss = mss;
    tsk->send_unacked = init_seq;
    tsk->send_next = init_seq + 1U;
    tsk->send_max = init_seq + 1U;
    tsk->peer_window = 0;
    tsk->cong_window = 4U * mss;
    tsk->slow_start_thresh = 65535U;
    tsk->cong_acked = 0;
    tsk->dup_acks = 0;
    tsk->retries = 0;
    tsk->srtt = 0;
    tsk->rttvar = 0;
    tsk->rexmit_ticks = time_ticks_from_ms(TCP_RTO_INIT_MS);
    tsk->tcp_flags = (tsk->tcp_flags & TCP_F_BOUND_IP) | TCP_F_RTT_ACTIVE;
    tsk->rtt_probe_seq = tsk->send_next;
    tsk->rtt_start_ts = time_read();
}

struct sock *tcpsock_create(void)
{
    struct tcpsock *tsk = kmalloc(sizeof(*tsk), ALLOC_WAIT | ALLOC_ZERO);

    if (!tsk)
        return NULL;

    tcp_sock_init(tsk);
    return &tsk->sk;
}

static void tcp_destroy(struct sock *sk)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    unsigned long flags;

    spin_lock_irqsave(&tcpreaper.lock, flags);
    list_add_tail(&tsk->reap_node, &tcpreaper.list);
    spin_unlock_irqrestore(&tcpreaper.lock, flags);
    workqueue_enqueue(syswq, &tcpreaper.work);
}

void tcp_abort(struct tcpsock *tsk, int err)
{
    assert_spin_locked(&tsk->wq.lock);
    if (err)
        store_relaxed(&tsk->sk.err, err);
    tsk->state = TCP_CLOSED;
    tcp_tmr_stop(tsk);
    tsk->tcp_flags |= TCP_F_SHUT_RD | TCP_F_SHUT_WR;
    tsk->tcp_flags &= ~TCP_F_FIN_QUEUED;
    wake_up_all_locked(&tsk->wq);
}

void tcp_tx_commit(struct tcpsock *tsk, struct tcp_tx *tx,
                   unsigned long irqflags)
{
    __be32 local_ip = tsk->local_ip;
    __be32 peer_ip = tsk->peer_ip;

    assert_spin_locked(&tsk->wq.lock);
    spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
    tcp_xmit_q(&tx->q, local_ip, peer_ip);
    if (tx->flags & TCP_TX_ACCEPT)
        tcp_child_accept(tsk);
    if (tx->flags & TCP_TX_DETACH)
        tcp_child_detach(tsk);
    if (tx->flags & TCP_TX_UNLINK)
        tcptable_del(tsk);
}

uint32_t tcp_random_seq(void)
{
    uint32_t seq = 0;

    getrandom(&seq, sizeof(seq));
    return seq;
}

void tcp_child_detach(struct tcpsock *child)
{
    struct tcpsock *parent;
    unsigned long flags;
    bool drop_child = false;

    spin_lock_irqsave(&child->wq.lock, flags);
    parent = child->parent;
    child->parent = NULL;
    spin_unlock_irqrestore(&child->wq.lock, flags);

    if (!parent)
        return;

    spin_lock_irqsave(&parent->wq.lock, flags);
    if (parent->state == TCP_LISTEN && !list_empty(&child->accept_node)) {
        list_del_init(&child->accept_node);
        if (parent->syn_count)
            parent->syn_count--;
        drop_child = true;
    }
    spin_unlock_irqrestore(&parent->wq.lock, flags);

    if (drop_child)
        sock_put(&child->sk);
    sock_put(&parent->sk);
}

void tcp_child_accept(struct tcpsock *child)
{
    struct tcpsock *parent;
    unsigned long flags;

    spin_lock_irqsave(&child->wq.lock, flags);
    parent = child->parent;
    if (parent)
        sock_get(&parent->sk);
    spin_unlock_irqrestore(&child->wq.lock, flags);

    if (!parent)
        return;

    spin_lock_irqsave(&parent->wq.lock, flags);
    if (parent->state == TCP_LISTEN && !list_empty(&child->accept_node)) {
        list_del_init(&child->accept_node);
        if (parent->syn_count)
            parent->syn_count--;
        list_add_tail(&child->accept_node, &parent->accept_queue);
        parent->accept_count++;
        wake_up_all_locked(&parent->wq);
    }
    spin_unlock_irqrestore(&parent->wq.lock, flags);

    sock_put(&parent->sk);
}

static void tcp_fin_start(struct tcpsock *tsk, struct tcp_tx *tx)
{
    assert_spin_locked(&tsk->wq.lock);
    tsk->tcp_flags |= TCP_F_SHUT_WR;
    if (tsk->state == TCP_SYN_SENT) {
        tsk->tcp_flags |= TCP_F_FIN_QUEUED;
        return;
    }
    if (tsk->state == TCP_ESTABLISHED) {
        tsk->state = TCP_FIN_WAIT_1;
        tsk->tcp_flags |= TCP_F_FIN_QUEUED;
        tcp_xmit_data(tsk, tx);
    } else if (tsk->state == TCP_CLOSE_WAIT) {
        tsk->state = TCP_LAST_ACK;
        tsk->tcp_flags |= TCP_F_FIN_QUEUED;
        tcp_xmit_data(tsk, tx);
    }
}

static void tcp_children_reset(struct list_head *children)
{
    struct tcpsock *child;
    struct tcpsock *next;

    list_for_each_entry_safe (child, next, children, accept_node) {
        struct tcp_tx tx = TCP_TX_INIT(tx);
        struct tcpsock *parent_ref;
        unsigned long flags;

        list_del_init(&child->accept_node);
        spin_lock_irqsave(&child->wq.lock, flags);
        parent_ref = child->parent;
        child->parent = NULL;
        if (child->state != TCP_CLOSED) {
            tcp_xmit_ctrl(child, &tx, child->send_next, TCP_RST);
            tcp_abort(child, 0);
        }
        tx.flags |= TCP_TX_UNLINK;
        tcp_tx_commit(child, &tx, flags);

        if (parent_ref)
            sock_put(&parent_ref->sk);
        sock_put(&child->sk);
    }
}

static void tcp_listen_stop(struct tcpsock *tsk, uint16_t extra_flags,
                            struct list_head *syn_drop,
                            struct list_head *acc_drop)
{
    assert_spin_locked(&tsk->wq.lock);
    tsk->state = TCP_CLOSED;
    tsk->tcp_flags |= extra_flags;
    list_splice_init(&tsk->syn_queue, syn_drop);
    list_splice_init(&tsk->accept_queue, acc_drop);
    tsk->syn_count = 0;
    tsk->accept_count = 0;
    wake_up_all_locked(&tsk->wq);
}

static void tcp_listen_finish(struct tcpsock *tsk, struct list_head *syn_drop,
                              struct list_head *acc_drop)
{
    tcptable_del(tsk);
    tcp_children_reset(syn_drop);
    tcp_children_reset(acc_drop);
}

static int tcp_bind(struct sock *sk, const struct sockaddr_storage *addr,
                    socklen_t addrlen)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;
    bool reuse = (load_relaxed(&sk->flags) & SOCK_F_REUSEADDR) != 0;
    __be16 port;
    unsigned long tflags;
    unsigned long sflags;
    int ret = 0;

    if (addrlen < sizeof(*in))
        return -EINVAL;
    if (in->family != AF_INET)
        return -EAFNOSUPPORT;
    if (in->addr && !ipv4dev_find(in->addr))
        return -EADDRNOTAVAIL;

    spin_lock_irqsave(&tcptable.lock, tflags);
    spin_lock_irqsave(&tsk->wq.lock, sflags);
    if (tsk->state != TCP_CLOSED || tsk->local_port ||
        !list_empty(&tsk->table_node)) {
        ret = -EINVAL;
        goto unlock;
    }

    if (in->port) {
        if (tcp_port_conflict_locked(tsk, in->addr, in->port, reuse)) {
            ret = -EADDRINUSE;
            goto unlock;
        }
        port = in->port;
    } else {
        port = tcp_port_alloc_locked(in->addr);
        if (!port) {
            ret = -EADDRINUSE;
            goto unlock;
        }
    }

    tsk->local_ip = in->addr;
    tsk->local_port = port;
    if (in->addr)
        tsk->tcp_flags |= TCP_F_BOUND_IP;
    sock_get(&tsk->sk);
    list_add_tail(&tsk->table_node, &tcptable.bound);

unlock:
    spin_unlock_irqrestore(&tsk->wq.lock, sflags);
    spin_unlock_irqrestore(&tcptable.lock, tflags);
    return ret;
}

static int tcp_listen(struct sock *sk, int backlog)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    bool reuse = (load_relaxed(&sk->flags) & SOCK_F_REUSEADDR) != 0;
    unsigned long tflags;
    unsigned long sflags;
    int ret = 0;

    spin_lock_irqsave(&tcptable.lock, tflags);
    spin_lock_irqsave(&tsk->wq.lock, sflags);
    if (tsk->state == TCP_LISTEN) {
        tsk->backlog = (uint32_t)MAX(backlog, 1);
        goto unlock;
    }
    if (tsk->state != TCP_CLOSED) {
        ret = -EINVAL;
        goto unlock;
    }

    if (!tsk->local_port) {
        tsk->local_port = tcp_port_alloc_locked(tsk->local_ip);
        if (!tsk->local_port) {
            ret = -EADDRINUSE;
            goto unlock;
        }
    } else if (tcp_port_conflict_locked(tsk, tsk->local_ip, tsk->local_port,
                                        reuse)) {
        ret = -EADDRINUSE;
        goto unlock;
    }

    tsk->backlog = (uint32_t)MAX(backlog, 1);
    tsk->state = TCP_LISTEN;
    if (list_empty(&tsk->table_node)) {
        sock_get(&tsk->sk);
        list_add_tail(&tsk->table_node, &tcptable.listen);
    } else {
        list_del_init(&tsk->table_node);
        list_add_tail(&tsk->table_node, &tcptable.listen);
    }

unlock:
    spin_unlock_irqrestore(&tsk->wq.lock, sflags);
    spin_unlock_irqrestore(&tcptable.lock, tflags);
    return ret;
}

static bool tcp_accept_ready(const void *ctx)
{
    const struct tcpsock *tsk = ctx;

    return !list_empty(&tsk->accept_queue) || tsk->state != TCP_LISTEN;
}

static struct sock *tcp_accept(struct sock *sk, unsigned int flags,
                               struct sockaddr_storage *addr,
                               socklen_t *addrlen)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    struct tcpsock *child = NULL;
    struct tcpsock *parent_ref = NULL;
    uint64_t deadline = sock_deadline(load_relaxed(&sk->rcvtimeo));
    unsigned long irqflags;
    int ret;

    for (;;) {
        spin_lock_irqsave(&tsk->wq.lock, irqflags);
        if (tsk->state != TCP_LISTEN) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return ERR_PTR(-EINVAL);
        }
        if (!list_empty(&tsk->accept_queue)) {
            child = list_first_entry(&tsk->accept_queue, struct tcpsock,
                                     accept_node);
            list_del_init(&child->accept_node);
            if (tsk->accept_count)
                tsk->accept_count--;
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            break;
        }
        if (flags & MSG_DONTWAIT) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return ERR_PTR(-EAGAIN);
        }
        spin_unlock_irqrestore(&tsk->wq.lock, irqflags);

        ret = sock_wait(&tsk->wq, tcp_accept_ready, tsk, deadline);
        if (ret)
            return ERR_PTR(ret);
    }

    spin_lock_irqsave(&child->wq.lock, irqflags);
    parent_ref = child->parent;
    child->parent = NULL;
    if (addr)
        sock_addr_set(addr, addrlen, child->peer_ip, child->peer_port);
    spin_unlock_irqrestore(&child->wq.lock, irqflags);

    if (parent_ref)
        sock_put(&parent_ref->sk);
    return &child->sk;
}

static bool tcp_connect_ready(const void *ctx)
{
    const struct tcpsock *tsk = ctx;

    return tsk->state != TCP_SYN_SENT;
}

static int tcp_connect_err(enum tcp_state state)
{
    if (state == TCP_ESTABLISHED)
        return -EISCONN;
    if (state == TCP_SYN_SENT)
        return -EALREADY;
    return (state == TCP_CLOSED) ? 0 : -EINVAL;
}

static void tcp_ring_install(struct tcpsock *tsk, struct tcp_ring *sbuf,
                             struct tcp_ring *rbuf)
{
    if (!tsk->send_buf.buf) {
        tsk->send_buf = *sbuf;
        *sbuf = (struct tcp_ring){0};
    } else {
        tsk->send_buf.head = 0;
        tsk->send_buf.len = 0;
    }
    if (!tsk->recv_buf.buf) {
        tsk->recv_buf = *rbuf;
        *rbuf = (struct tcp_ring){0};
    } else {
        tsk->recv_buf.head = 0;
        tsk->recv_buf.len = 0;
    }
}

static int tcp_connect(struct sock *sk, const struct sockaddr_storage *addr,
                       socklen_t addrlen, unsigned int mflags)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    const struct sockaddr_ipv4 *in = (const struct sockaddr_ipv4 *)addr;
    struct tcp_tx tx = TCP_TX_INIT(tx);
    struct tcp_ring sbuf = {0};
    struct tcp_ring rbuf = {0};
    struct routeresult rt;
    uint32_t init_seq;
    __be32 dst_ip;
    __be32 local_ip;
    __be16 local_port;
    bool drop_old = false;
    unsigned long tflags;
    unsigned long sflags;
    int ret;

    if (addrlen < sizeof(*in))
        return -EINVAL;
    if (in->family != AF_INET)
        return -EAFNOSUPPORT;

    spin_lock_irqsave(&tsk->wq.lock, sflags);
    ret = tcp_connect_err(tsk->state);
    spin_unlock_irqrestore(&tsk->wq.lock, sflags);
    if (ret)
        return ret;

    if (!in->port)
        return -EINVAL;
    dst_ip = in->addr ? in->addr : IPV4_LOOPBACK;

    ret = route_lookup(dst_ip, &rt);
    if (ret)
        return ret;
    if (rt.type == RT_BROADCAST)
        return -ENETUNREACH;

    ret = tcp_ring_alloc(&sbuf, load_relaxed(&sk->sndbuf), ALLOC_WAIT);
    if (ret)
        return ret;
    ret = tcp_ring_alloc(&rbuf, load_relaxed(&sk->rcvbuf), ALLOC_WAIT);
    if (ret) {
        tcp_ring_free(&sbuf);
        return ret;
    }

    spin_lock_irqsave(&tcptable.lock, tflags);
    spin_lock_irqsave(&tsk->wq.lock, sflags);
    ret = tcp_connect_err(tsk->state);
    if (ret)
        goto unlock;

    local_ip = (tsk->tcp_flags & TCP_F_BOUND_IP) ? tsk->local_ip : rt.src;
    local_port =
        tsk->local_port ? tsk->local_port : tcp_port_alloc_locked(local_ip);
    if (!local_port) {
        ret = -EADDRINUSE;
        goto unlock;
    }

    if (tcptable_exists_locked(tsk, local_ip, local_port, dst_ip, in->port)) {
        ret = -EADDRNOTAVAIL;
        goto unlock;
    }

    if (!list_empty(&tsk->table_node)) {
        list_del_init(&tsk->table_node);
        drop_old = true;
    }

    init_seq = tcp_random_seq();
    tsk->local_ip = local_ip;
    tsk->local_port = local_port;
    tsk->peer_ip = dst_ip;
    tsk->peer_port = in->port;
    tcp_ring_install(tsk, &sbuf, &rbuf);
    tcp_conn_init(tsk, init_seq, tcp_xmit_mss(&rt), TCP_SYN_SENT);
    sock_get(&tsk->sk);
    list_add_tail(&tsk->table_node, &tcptable.active);

    tcp_xmit_ctrl(tsk, &tx, init_seq, TCP_SYN);
    tcp_tmr_set(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);

unlock:
    spin_unlock_irqrestore(&tsk->wq.lock, sflags);
    spin_unlock_irqrestore(&tcptable.lock, tflags);
    tcp_ring_free(&sbuf);
    tcp_ring_free(&rbuf);
    if (drop_old)
        sock_put(&tsk->sk);
    if (ret)
        return ret;

    tcp_xmit_q(&tx.q, local_ip, dst_ip);

    if (mflags & MSG_DONTWAIT)
        return -EINPROGRESS;

    ret = sock_wait(&tsk->wq, tcp_connect_ready, tsk,
                    sock_deadline(load_relaxed(&sk->sndtimeo)));
    if (ret) {
        if (ret == -EAGAIN)
            return -EINPROGRESS;
        return (ret == -ERESTARTSYS) ? -EINTR : ret;
    }

    spin_lock_irqsave(&tsk->wq.lock, sflags);
    if (tsk->state == TCP_CLOSED) {
        int err = xchg(&tsk->sk.err, 0);

        spin_unlock_irqrestore(&tsk->wq.lock, sflags);
        return err ? -err : -ECONNREFUSED;
    }
    spin_unlock_irqrestore(&tsk->wq.lock, sflags);
    return 0;
}

static int tcp_getsockname(struct sock *sk, struct sockaddr_storage *addr,
                           socklen_t *addrlen)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    sock_addr_set(addr, addrlen, tsk->local_ip, tsk->local_port);
    spin_unlock_irqrestore(&tsk->wq.lock, flags);
    return 0;
}

static int tcp_getpeername(struct sock *sk, struct sockaddr_storage *addr,
                           socklen_t *addrlen)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    if (tcp_state_in(tsk, TCPF_CLOSED | TCPF_LISTEN) || !tsk->peer_ip) {
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        return -ENOTCONN;
    }
    sock_addr_set(addr, addrlen, tsk->peer_ip, tsk->peer_port);
    spin_unlock_irqrestore(&tsk->wq.lock, flags);
    return 0;
}

static bool tcp_send_ready(const void *ctx)
{
    const struct tcpsock *tsk = ctx;

    if (tsk->state == TCP_CLOSED || (tsk->tcp_flags & TCP_F_SHUT_WR) ||
        !tcp_state_in(tsk, TCPF_CAN_SEND))
        return true;
    return tcp_ring_space(&tsk->send_buf) > 0;
}

static ssize_t tcp_send_err(struct tcpsock *tsk, unsigned int flags,
                            size_t total)
{
    int err;

    if (total)
        return (ssize_t)total;
    err = xchg(&tsk->sk.err, 0);
    if (!err)
        sock_sigpipe(flags);
    return err ? -err : -EPIPE;
}

static ssize_t tcp_send_chunk(struct tcpsock *tsk, const uint8_t *buf,
                              size_t len, unsigned int flags, uint64_t deadline,
                              size_t *total)
{
    size_t copied = 0;

    while (copied < len) {
        struct tcp_tx tx = TCP_TX_INIT(tx);
        unsigned long irqflags;
        uint32_t wrote;
        int ret;

        spin_lock_irqsave(&tsk->wq.lock, irqflags);
        if (tsk->state == TCP_CLOSED || (tsk->tcp_flags & TCP_F_SHUT_WR)) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return tcp_send_err(tsk, flags, *total);
        }
        if (!tcp_state_in(tsk, TCPF_CAN_SEND)) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return *total ? (ssize_t)*total : -ENOTCONN;
        }
        wrote = tcp_ring_write(&tsk->send_buf, buf + copied,
                               (uint32_t)(len - copied));
        if (wrote)
            tcp_xmit_data(tsk, &tx);
        tcp_tx_commit(tsk, &tx, irqflags);

        if (wrote) {
            copied += wrote;
            *total += wrote;
            continue;
        }
        if (flags & MSG_DONTWAIT)
            return *total ? (ssize_t)*total : -EAGAIN;
        ret = sock_wait(&tsk->wq, tcp_send_ready, tsk, deadline);
        if (ret)
            return *total ? (ssize_t)*total : ret;
    }
    return 0;
}

static ssize_t tcp_sendto(struct sock *sk, struct kiov *iov, unsigned int flags,
                          const struct sockaddr_storage *addr,
                          socklen_t addrlen)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    uint8_t chunk[512];
    uint64_t deadline = sock_deadline(load_relaxed(&sk->sndtimeo));
    size_t total = 0;
    int ret;

    (void)addr;
    (void)addrlen;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;

    while (iov->count > 0) {
        size_t take = MIN(iov->count, sizeof(chunk));
        unsigned long irqflags;
        ssize_t res;

        spin_lock_irqsave(&tsk->wq.lock, irqflags);
        if (tsk->state == TCP_CLOSED || (tsk->tcp_flags & TCP_F_SHUT_WR)) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return tcp_send_err(tsk, flags, total);
        }
        if (!tcp_state_in(tsk, TCPF_CAN_SEND)) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return total ? (ssize_t)total : -ENOTCONN;
        }
        if (!tcp_ring_space(&tsk->send_buf)) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            if (flags & MSG_DONTWAIT)
                return total ? (ssize_t)total : -EAGAIN;
            ret = sock_wait(&tsk->wq, tcp_send_ready, tsk, deadline);
            if (ret)
                return total ? (ssize_t)total : ret;
            continue;
        }
        take = MIN(take, (size_t)tcp_ring_space(&tsk->send_buf));
        spin_unlock_irqrestore(&tsk->wq.lock, irqflags);

        if (copy_from_kiov(chunk, take, iov) != take)
            return total ? (ssize_t)total : -EFAULT;

        res = tcp_send_chunk(tsk, chunk, take, flags, deadline, &total);
        if (res != 0)
            return res;
    }

    return (ssize_t)total;
}

static bool tcp_recv_ready(const void *ctx)
{
    const struct tcpsock *tsk = ctx;

    return tsk->recv_buf.len > 0 || (tsk->tcp_flags & TCP_F_SHUT_RD) ||
           !tcp_state_in(tsk, TCPF_CAN_RCV | TCPF_SYN_SENT | TCPF_SYN_RCVD);
}

static ssize_t tcp_recvfrom(struct sock *sk, struct kiov *iov,
                            unsigned int flags, struct sockaddr_storage *addr,
                            socklen_t *addrlen)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    uint8_t chunk[512];
    uint64_t deadline = sock_deadline(load_relaxed(&sk->rcvtimeo));
    size_t total = 0;
    uint32_t peek_off = 0;
    int ret;

    if (flags & MSG_OOB)
        return -EOPNOTSUPP;
    if (!iov->count)
        return 0;

    while (iov->count > 0) {
        struct tcp_tx tx = TCP_TX_INIT(tx);
        uint32_t got = 0;
        bool peek_more = false;
        unsigned long irqflags;

        spin_lock_irqsave(&tsk->wq.lock, irqflags);
        if (tsk->state == TCP_LISTEN ||
            (tsk->state == TCP_CLOSED && !(tsk->tcp_flags & TCP_F_SHUT_RD) &&
             !load_relaxed(&tsk->sk.err) && !tsk->recv_buf.len)) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return total ? (ssize_t)total : -ENOTCONN;
        }
        if (tsk->recv_buf.len > peek_off) {
            uint32_t want = (uint32_t)MIN(iov->count, sizeof(chunk));
            uint16_t old_win = tcp_rcv_win(tsk);

            if (flags & MSG_PEEK) {
                got = tcp_ring_peek(&tsk->recv_buf, peek_off, chunk, want);
                peek_off += got;
                peek_more = (peek_off < tsk->recv_buf.len);
            } else {
                got = tcp_ring_read(&tsk->recv_buf, chunk, want);
                if (old_win < tsk->mss && tcp_rcv_win(tsk) >= tsk->mss &&
                    tcp_state_in(tsk, TCPF_CAN_RCV))
                    tcp_xmit_ctrl(tsk, &tx, tsk->send_next, TCP_ACK);
            }
            if (addr && !total)
                sock_addr_set(addr, addrlen, tsk->peer_ip, tsk->peer_port);
            tcp_tx_commit(tsk, &tx, irqflags);

            if (copy_to_kiov(chunk, got, iov) != got)
                return total ? (ssize_t)total : -EFAULT;
            total += got;
            if ((flags & MSG_PEEK) && !peek_more)
                break;
            continue;
        }

        if ((tsk->tcp_flags & TCP_F_SHUT_RD) ||
            !tcp_state_in(tsk, TCPF_CAN_RCV | TCPF_SYN_SENT | TCPF_SYN_RCVD)) {
            int err;

            if (total) {
                spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
                return (ssize_t)total;
            }
            err = xchg(&tsk->sk.err, 0);
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return err ? -err : 0;
        }

        if (total && (!(flags & MSG_WAITALL) || (flags & MSG_PEEK))) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            break;
        }

        if (flags & MSG_DONTWAIT) {
            spin_unlock_irqrestore(&tsk->wq.lock, irqflags);
            return total ? (ssize_t)total : -EAGAIN;
        }
        spin_unlock_irqrestore(&tsk->wq.lock, irqflags);

        ret = sock_wait(&tsk->wq, tcp_recv_ready, tsk, deadline);
        if (ret)
            return total ? (ssize_t)total : ret;
    }

    return (ssize_t)total;
}

static int tcp_shutdown(struct sock *sk, int how)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    struct tcp_tx tx = TCP_TX_INIT(tx);
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    if (tsk->state == TCP_LISTEN) {
        struct list_head syn_drop = LIST_INIT_HEAD(syn_drop);
        struct list_head acc_drop = LIST_INIT_HEAD(acc_drop);
        uint16_t sflags =
            TCP_F_SHUT_RD | ((how == SHUT_RDWR) ? TCP_F_SHUT_WR : 0);

        if (how == SHUT_WR) {
            spin_unlock_irqrestore(&tsk->wq.lock, flags);
            return -ENOTCONN;
        }
        tcp_listen_stop(tsk, sflags, &syn_drop, &acc_drop);
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        tcp_listen_finish(tsk, &syn_drop, &acc_drop);
        return 0;
    }
    if (tsk->state == TCP_CLOSED) {
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        return -ENOTCONN;
    }

    if (how == SHUT_RD || how == SHUT_RDWR)
        tsk->tcp_flags |= TCP_F_SHUT_RD;

    if (how == SHUT_WR || how == SHUT_RDWR)
        tcp_fin_start(tsk, &tx);

    wake_up_all_locked(&tsk->wq);
    tcp_tx_commit(tsk, &tx, flags);
    return 0;
}

static poll_t tcp_poll(struct sock *sk, struct poll_table *table)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    poll_t mask = 0;
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    if (table)
        poll_add(&tsk->wq, table);

    if (tsk->state == TCP_LISTEN) {
        if (!list_empty(&tsk->accept_queue))
            mask |= POLLIN;
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        return mask;
    }

    if (tsk->recv_buf.len > 0 || (tsk->tcp_flags & TCP_F_SHUT_RD))
        mask |= POLLIN;
    if ((tcp_state_in(tsk, TCPF_CAN_SEND) &&
         tcp_ring_space(&tsk->send_buf) > 0) ||
        (tsk->tcp_flags & TCP_F_SHUT_WR))
        mask |= POLLOUT;
    if (tsk->state == TCP_CLOSED ||
        (tsk->tcp_flags & (TCP_F_SHUT_RD | TCP_F_SHUT_WR)) ==
            (TCP_F_SHUT_RD | TCP_F_SHUT_WR))
        mask |= POLLHUP;
    if (tsk->state == TCP_CLOSED)
        mask |= POLLIN | POLLOUT;
    if (load_relaxed(&tsk->sk.err))
        mask |= POLLERR;
    spin_unlock_irqrestore(&tsk->wq.lock, flags);
    return mask;
}

static void tcp_close(struct sock *sk)
{
    struct tcpsock *tsk = to_tcpsock(sk);
    struct tcp_tx tx = TCP_TX_INIT(tx);
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    if (tsk->state == TCP_LISTEN) {
        struct list_head syn_drop = LIST_INIT_HEAD(syn_drop);
        struct list_head acc_drop = LIST_INIT_HEAD(acc_drop);

        tcp_listen_stop(tsk, TCP_F_ORPHAN | TCP_F_SHUT_RD | TCP_F_SHUT_WR,
                        &syn_drop, &acc_drop);
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        tcp_listen_finish(tsk, &syn_drop, &acc_drop);
        return;
    }

    tsk->tcp_flags |= TCP_F_ORPHAN | TCP_F_SHUT_RD | TCP_F_SHUT_WR;

    if (tcp_state_in(tsk, TCPF_CLOSED | TCPF_SYN_SENT)) {
        tcp_abort(tsk, 0);
        tx.flags |= TCP_TX_UNLINK;
    } else if (tsk->recv_buf.len > 0 &&
               !tcp_state_in(tsk,
                             TCPF_TIME_WAIT | TCPF_CLOSING | TCPF_LAST_ACK)) {
        tcp_xmit_ctrl(tsk, &tx, tsk->send_next, TCP_RST);
        tcp_abort(tsk, 0);
        tx.flags |= TCP_TX_UNLINK;
    } else if (tcp_state_in(tsk, TCPF_CAN_SEND)) {
        tcp_fin_start(tsk, &tx);
    } else if (tsk->state == TCP_FIN_WAIT_2) {
        tcp_tmr_set(tsk, TCP_TMR_FINWAIT2, time_ticks_from_ms(TCP_FINWAIT2_MS));
    }

    wake_up_all_locked(&tsk->wq);
    tcp_tx_commit(tsk, &tx, flags);
}

static const struct sock_operations tcp_sock_operations = {
    .bind = tcp_bind,
    .listen = tcp_listen,
    .accept = tcp_accept,
    .connect = tcp_connect,
    .getsockname = tcp_getsockname,
    .getpeername = tcp_getpeername,
    .sendto = tcp_sendto,
    .recvfrom = tcp_recvfrom,
    .shutdown = tcp_shutdown,
    .poll = tcp_poll,
    .close = tcp_close,
    .destroy = tcp_destroy,
};
