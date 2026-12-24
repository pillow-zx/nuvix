#include <nuvix/alloc.h>
#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/spinlock.h>
#include <nuvix/time.h>

#include "inet.h"
#include "route.h"
#include "tcp.h"

static uint16_t tcp_rcv_mss(const struct tcphdr *hdr, size_t hlen)
{
    const uint8_t *p = (const uint8_t *)hdr + TCP_HLEN_MIN;
    const uint8_t *end = (const uint8_t *)hdr + hlen;

    while (p < end) {
        uint8_t kind = p[0];

        if (kind == TCP_OPT_EOL)
            break;
        if (kind == TCP_OPT_NOP) {
            p++;
            continue;
        }
        if (p + 2 > end)
            break;
        uint8_t len = p[1];
        if (len < 2 || p + len > end)
            break;
        if (kind == TCP_OPT_MSS && len == TCP_OPT_MSS_LEN) {
            uint16_t mss = ((uint16_t)p[2] << 8) | p[3];

            return (uint16_t)CLAMP((uint32_t)mss, TCP_MSS_MIN, TCP_MSS_MAX);
        }
        p += len;
    }
    return TCP_MSS_DEFAULT;
}

static bool tcp_rcv_seq_ok(const struct tcpsock *tsk, uint32_t seq,
                           uint32_t end_seq, uint32_t seg_len)
{
    uint32_t window = tcp_rcv_win(tsk);

    if (!seg_len) {
        if (!window)
            return seq == tsk->recv_next;
        return tcp_seq_after_eq(seq, tsk->recv_next) &&
               tcp_seq_before(seq, tsk->recv_next + window);
    }

    return window > 0 && tcp_seq_before(seq, tsk->recv_next + window) &&
           tcp_seq_after(end_seq, tsk->recv_next);
}

void tcp_ooo_clear(struct tcpsock *tsk)
{
    struct netbuff *nb;
    struct netbuff *next;

    list_for_each_entry_safe (nb, next, &tsk->reorder_queue, node) {
        list_del_init(&nb->node);
        netbuff_free(nb);
    }
    tsk->reorder_count = 0;
}

static void tcp_ooo_insert(struct tcpsock *tsk, struct netbuff *nb,
                           uint32_t seq, uint32_t end_seq, uint8_t flags)
{
    struct tcp_reorder *meta = (struct tcp_reorder *)nb->cb;
    struct netbuff *pos;

    assert_spin_locked(&tsk->wq.lock);
    meta->seq = seq;
    meta->end_seq = end_seq;
    meta->flags = flags & TCP_FIN;

    list_for_each_entry (pos, &tsk->reorder_queue, node) {
        struct tcp_reorder *pmeta = (struct tcp_reorder *)pos->cb;

        if (tcp_seq_before_eq(pmeta->seq, seq) &&
            tcp_seq_after_eq(pmeta->end_seq, end_seq) &&
            ((pmeta->flags & TCP_FIN) || !(flags & TCP_FIN))) {
            netbuff_free(nb);
            return;
        }
        if (tcp_seq_before(seq, pmeta->seq)) {
            list_add_tail(&nb->node, &pos->node);
            tsk->reorder_count++;
            goto trim;
        }
    }

    if (tsk->reorder_count >= TCP_REORDER_MAX) {
        netbuff_free(nb);
        return;
    }
    list_add_tail(&nb->node, &tsk->reorder_queue);
    tsk->reorder_count++;

trim:
    while (tsk->reorder_count > TCP_REORDER_MAX) {
        struct netbuff *tail =
            list_entry(tsk->reorder_queue.prev, struct netbuff, node);

        list_del_init(&tail->node);
        netbuff_free(tail);
        tsk->reorder_count--;
    }
}

static void tcp_ooo_drain(struct tcpsock *tsk, bool *got_fin)
{
    struct netbuff *nb;
    struct netbuff *next;

    assert_spin_locked(&tsk->wq.lock);
    if (*got_fin)
        return;

    list_for_each_entry_safe (nb, next, &tsk->reorder_queue, node) {
        struct tcp_reorder *meta = (struct tcp_reorder *)nb->cb;
        uint32_t overlap;
        uint32_t payload_len;
        uint32_t wrote;

        if (tcp_seq_before_eq(meta->end_seq, tsk->recv_next)) {
            list_del_init(&nb->node);
            tsk->reorder_count--;
            netbuff_free(nb);
            continue;
        }
        if (tcp_seq_after(meta->seq, tsk->recv_next))
            break;

        overlap = tsk->recv_next - meta->seq;
        payload_len = (netbuff_len(nb) > overlap)
                          ? (uint32_t)(netbuff_len(nb) - overlap)
                          : 0;
        wrote = payload_len ? tcp_ring_write(&tsk->recv_buf, nb->data + overlap,
                                             payload_len)
                            : 0;
        tsk->recv_next += wrote;

        if (wrote < payload_len) {
            netbuff_pull(nb, overlap + wrote);
            meta->seq += overlap + wrote;
            break;
        }

        if (meta->flags & TCP_FIN) {
            *got_fin = true;
            tsk->recv_next += 1U;
        }

        list_del_init(&nb->node);
        tsk->reorder_count--;
        netbuff_free(nb);
        if (*got_fin)
            break;
    }
}

static void tcp_cc_ack(struct tcpsock *tsk, uint32_t acked)
{
    if (tsk->cong_window < tsk->slow_start_thresh) {
        tsk->cong_window = MIN(
            tsk->cong_window + MIN(acked, (uint32_t)tsk->mss), TCP_RING_MAX);
        return;
    }

    tsk->cong_acked += acked;
    while (tsk->cong_acked >= tsk->cong_window) {
        tsk->cong_acked -= tsk->cong_window;
        tsk->cong_window = MIN(tsk->cong_window + tsk->mss, TCP_RING_MAX);
    }
}

static void tcp_conn_estab(struct tcpsock *tsk, uint32_t seq, uint32_t ack,
                           uint16_t window)
{
    assert_spin_locked(&tsk->wq.lock);
    tsk->send_unacked = ack;
    tsk->peer_window = window;
    tsk->win_update_seq = seq;
    tsk->win_update_ack = ack;
    tsk->retries = 0;
    if (tsk->tcp_flags & TCP_F_RTT_ACTIVE) {
        tcp_rtt_update(tsk, time_read() - tsk->rtt_start_ts);
        tsk->tcp_flags &= ~TCP_F_RTT_ACTIVE;
    }
    tsk->state =
        (tsk->tcp_flags & TCP_F_FIN_QUEUED) ? TCP_FIN_WAIT_1 : TCP_ESTABLISHED;
    tcp_tmr_stop(tsk);
}

static bool tcp_rcv_finack(struct tcpsock *tsk, struct tcp_tx *tx)
{
    tsk->tcp_flags &= ~TCP_F_FIN_QUEUED;

    switch (tsk->state) {
    case TCP_FIN_WAIT_1:
        tsk->state = TCP_FIN_WAIT_2;
        if (tsk->tcp_flags & TCP_F_ORPHAN)
            tcp_tmr_set(tsk, TCP_TMR_FINWAIT2,
                        time_ticks_from_ms(TCP_FINWAIT2_MS));
        return true;
    case TCP_CLOSING:
        tsk->state = TCP_TIME_WAIT;
        tcp_tmr_set(tsk, TCP_TMR_TIMEWAIT, time_ticks_from_ms(TCP_TIMEWAIT_MS));
        return true;
    case TCP_LAST_ACK:
        tcp_abort(tsk, 0);
        tx->flags |= TCP_TX_UNLINK;
        return false;
    default:
        return true;
    }
}

static bool tcp_rcv_synrcvd(struct tcpsock *tsk, const struct tcphdr *hdr,
                            struct tcp_tx *tx)
{
    uint32_t seq = ntohl(hdr->seq);
    uint32_t ack = ntohl(hdr->ack);

    if (ack != tsk->send_next) {
        tcp_xmit_ctrl(tsk, tx, ack, TCP_RST);
        return false;
    }

    tcp_conn_estab(tsk, seq, ack, ntohs(hdr->window));
    tx->flags |= TCP_TX_ACCEPT;
    return true;
}

static bool tcp_win_update(struct tcpsock *tsk, uint32_t seq, uint32_t ack,
                           uint32_t new_window)
{
    uint32_t old_window = tsk->peer_window;

    if (!tcp_seq_before(tsk->win_update_seq, seq) &&
        !(tsk->win_update_seq == seq &&
          tcp_seq_before_eq(tsk->win_update_ack, ack)))
        return false;

    tsk->peer_window = new_window;
    tsk->win_update_seq = seq;
    tsk->win_update_ack = ack;
    if (old_window == 0 && new_window > 0) {
        tsk->retries = 0;
        tcp_rto_reset(tsk);
    }
    return new_window != old_window;
}

static bool tcp_rcv_ack(struct tcpsock *tsk, const struct tcphdr *hdr,
                        uint32_t seg_len, struct tcp_tx *tx)
{
    uint32_t seq = ntohl(hdr->seq);
    uint32_t ack = ntohl(hdr->ack);
    bool window_changed;

    if (tsk->state == TCP_SYN_RCVD)
        return tcp_rcv_synrcvd(tsk, hdr, tx);

    if (tcp_seq_after(ack, tsk->send_max)) {
        tcp_xmit_ctrl(tsk, tx, tsk->send_next, TCP_ACK);
        return false;
    }

    window_changed = tcp_win_update(tsk, seq, ack, ntohs(hdr->window));

    if (tcp_seq_after(ack, tsk->send_unacked) &&
        tcp_seq_before_eq(ack, tsk->send_max)) {
        uint32_t acked = ack - tsk->send_unacked;
        uint32_t data_acked = MIN(acked, tsk->send_buf.len);
        bool fin_acked =
            (acked > data_acked) && (tsk->tcp_flags & TCP_F_FIN_QUEUED);

        tcp_ring_consume(&tsk->send_buf, data_acked);
        tsk->send_unacked = ack;
        if (tcp_seq_after(ack, tsk->send_next))
            tsk->send_next = ack;
        tsk->dup_acks = 0;
        tsk->retries = 0;

        if ((tsk->tcp_flags & TCP_F_RTT_ACTIVE) &&
            tcp_seq_after_eq(ack, tsk->rtt_probe_seq)) {
            tcp_rtt_update(tsk, time_read() - tsk->rtt_start_ts);
            tsk->tcp_flags &= ~TCP_F_RTT_ACTIVE;
        }

        tcp_cc_ack(tsk, acked);
        if (tsk->send_unacked != tsk->send_max)
            tcp_tmr_set(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);
        else
            tcp_tmr_stop(tsk);
        wake_up_all_locked(&tsk->wq);
        return fin_acked ? tcp_rcv_finack(tsk, tx) : true;
    }

    if (ack == tsk->send_unacked && seg_len == 0 && !(hdr->flags & TCP_FIN) &&
        !window_changed && tsk->send_unacked != tsk->send_max &&
        tsk->dup_acks < 3U && ++tsk->dup_acks == 3U)
        tcp_xmit_retrans(tsk, tx);

    return true;
}

static void tcp_rcv_fin(struct tcpsock *tsk)
{
    tsk->tcp_flags |= TCP_F_SHUT_RD;
    if (tsk->state == TCP_ESTABLISHED) {
        tsk->state = TCP_CLOSE_WAIT;
    } else if (tsk->state == TCP_FIN_WAIT_1) {
        tsk->state = TCP_CLOSING;
    } else if (tsk->state == TCP_FIN_WAIT_2) {
        tsk->state = TCP_TIME_WAIT;
        tcp_tmr_set(tsk, TCP_TMR_TIMEWAIT, time_ticks_from_ms(TCP_TIMEWAIT_MS));
    }
    wake_up_all_locked(&tsk->wq);
}

static bool tcp_rcv_data(struct tcpsock *tsk, struct netbuff **nbp,
                         const struct tcphdr *hdr, uint32_t seg_len,
                         struct tcp_tx *tx, bool *need_ack)
{
    uint32_t seq = ntohl(hdr->seq);
    uint32_t end_seq = seq + seg_len + ((hdr->flags & TCP_FIN) ? 1U : 0U);
    bool got_fin = false;

    if (!tcp_state_in(tsk, TCPF_CAN_RCV))
        return true;

    if (!seg_len && !(hdr->flags & TCP_FIN))
        return true;

    if ((tsk->tcp_flags & TCP_F_ORPHAN) && seg_len > 0 &&
        tcp_seq_after(seq + seg_len, tsk->recv_next)) {
        tcp_xmit_ctrl(tsk, tx, tsk->send_next, TCP_RST);
        tcp_abort(tsk, 0);
        tx->flags |= TCP_TX_UNLINK;
        return false;
    }

    if (tcp_seq_before_eq(seq, tsk->recv_next)) {
        uint32_t overlap = tsk->recv_next - seq;
        uint32_t payload_len = (seg_len > overlap) ? (seg_len - overlap) : 0;
        uint32_t wrote =
            payload_len ? tcp_ring_write(&tsk->recv_buf, (*nbp)->data + overlap,
                                         payload_len)
                        : 0;

        tsk->recv_next += wrote;
        if (wrote == payload_len && (hdr->flags & TCP_FIN)) {
            got_fin = true;
            tsk->recv_next += 1U;
        }
        tcp_ooo_drain(tsk, &got_fin);
    } else {
        tcp_ooo_insert(tsk, *nbp, seq, end_seq, hdr->flags);
        *nbp = NULL;
    }

    *need_ack = true;
    wake_up_all_locked(&tsk->wq);
    if (got_fin)
        tcp_rcv_fin(tsk);
    return true;
}

static void tcp_rcv_timewait(struct tcpsock *tsk, const struct tcphdr *hdr,
                             uint32_t seg_len, struct tcp_tx *tx)
{
    uint32_t seq = ntohl(hdr->seq);
    uint32_t ack = ntohl(hdr->ack);
    uint32_t end_seq = seq + seg_len + ((hdr->flags & TCP_FIN) ? 1U : 0U);

    if ((hdr->flags & TCP_FIN) && !(hdr->flags & TCP_RST) &&
        end_seq == tsk->recv_next) {
        tcp_tmr_set(tsk, TCP_TMR_TIMEWAIT, time_ticks_from_ms(TCP_TIMEWAIT_MS));
        tcp_xmit_ctrl(tsk, tx, tsk->send_next, TCP_ACK);
        return;
    }

    if (!tcp_rcv_seq_ok(tsk, seq, end_seq, seg_len)) {
        if (!(hdr->flags & TCP_RST))
            tcp_xmit_ctrl(tsk, tx, tsk->send_next, TCP_ACK);
        return;
    }

    if (hdr->flags & TCP_RST)
        return;

    if (hdr->flags & TCP_SYN) {
        tcp_xmit_ctrl(tsk, tx, tsk->send_next, TCP_ACK);
        return;
    }

    if (!(hdr->flags & TCP_ACK))
        return;

    if (tcp_seq_after(ack, tsk->send_max)) {
        tcp_xmit_ctrl(tsk, tx, tsk->send_next, TCP_ACK);
        return;
    }

    if (hdr->flags & TCP_FIN) {
        tcp_tmr_set(tsk, TCP_TMR_TIMEWAIT, time_ticks_from_ms(TCP_TIMEWAIT_MS));
        tcp_xmit_ctrl(tsk, tx, tsk->send_next, TCP_ACK);
    }
}

static struct tcpsock *tcp_child_alloc(const struct tcpsock *parent,
                                       const struct tcphdr *hdr, __be32 src_ip,
                                       __be32 dst_ip, uint16_t mss)
{
    uint32_t sbuf_cap = load_relaxed(&parent->sk.sndbuf);
    uint32_t rbuf_cap = load_relaxed(&parent->sk.rcvbuf);
    struct tcpsock *child;
    uint32_t seq = ntohl(hdr->seq);
    uint32_t init_seq;

    child = kmalloc(sizeof(*child), ALLOC_NOWAIT | ALLOC_ZERO);
    if (!child)
        return NULL;

    tcp_sock_init(child);
    if (tcp_ring_alloc(&child->send_buf, sbuf_cap, ALLOC_NOWAIT) != 0 ||
        tcp_ring_alloc(&child->recv_buf, rbuf_cap, ALLOC_NOWAIT) != 0) {
        sock_put(&child->sk);
        return NULL;
    }

    init_seq = tcp_random_seq();
    child->sk.flags = load_relaxed(&parent->sk.flags) & SOCK_F_REUSEADDR;
    child->sk.sndbuf = child->send_buf.cap;
    child->sk.rcvbuf = child->recv_buf.cap;
    child->local_ip = dst_ip;
    child->local_port = hdr->dst;
    child->peer_ip = src_ip;
    child->peer_port = hdr->src;
    child->tcp_flags = TCP_F_BOUND_IP;
    tcp_conn_init(child, init_seq, mss, TCP_SYN_RCVD);
    child->peer_window = ntohs(hdr->window);
    child->win_update_seq = seq;
    child->win_update_ack = init_seq;
    child->recv_next = seq + 1U;
    return child;
}

static void tcp_rcv_listen(struct tcpsock *parent, const struct tcphdr *hdr,
                           size_t hlen, __be32 src_ip, __be32 dst_ip)
{
    struct tcp_tx tx = TCP_TX_INIT(tx);
    struct routeresult rt;
    struct tcpsock *child;
    uint16_t mss;
    unsigned long flags;

    if (hdr->flags & TCP_RST)
        return;

    if (hdr->flags & TCP_ACK) {
        struct tcp_segment rst = {
            .src_ip = dst_ip,
            .src_port = hdr->dst,
            .dst_ip = src_ip,
            .dst_port = hdr->src,
            .seq = ntohl(hdr->ack),
            .flags = TCP_RST,
        };
        tcp_xmit_rst(&rst);
        return;
    }

    if (!(hdr->flags & TCP_SYN) || route_lookup(src_ip, &rt) != 0)
        return;

    mss = MIN(tcp_xmit_mss(&rt), tcp_rcv_mss(hdr, hlen));
    child = tcp_child_alloc(parent, hdr, src_ip, dst_ip, mss);
    if (!child)
        return;

    spin_lock_irqsave(&parent->wq.lock, flags);
    if (parent->state != TCP_LISTEN || parent->syn_count >= TCP_SYN_QUEUE_MAX ||
        parent->syn_count + parent->accept_count >= MAX(parent->backlog, 1U)) {
        spin_unlock_irqrestore(&parent->wq.lock, flags);
        sock_put(&child->sk);
        return;
    }
    child->parent = to_tcpsock(sock_get(&parent->sk));
    sock_get(&child->sk);
    list_add_tail(&child->accept_node, &parent->syn_queue);
    parent->syn_count++;
    spin_unlock_irqrestore(&parent->wq.lock, flags);

    if (!tcptable_add(child, &tx)) {
        tcp_child_detach(child);
        sock_put(&child->sk);
        return;
    }

    tcp_xmit_q(&tx.q, dst_ip, src_ip);
    sock_put(&child->sk);
}

static void tcp_rcv_synsent(struct tcpsock *tsk, const struct tcphdr *hdr,
                            size_t hlen)
{
    struct tcp_tx tx = TCP_TX_INIT(tx);
    uint32_t seq = ntohl(hdr->seq);
    uint32_t ack = ntohl(hdr->ack);
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    if (tsk->state != TCP_SYN_SENT) {
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        return;
    }

    if ((hdr->flags & TCP_ACK) && ack != tsk->send_next) {
        if (!(hdr->flags & TCP_RST))
            tcp_xmit_ctrl(tsk, &tx, ack, TCP_RST);
        goto commit;
    }

    if (hdr->flags & TCP_RST) {
        if (hdr->flags & TCP_ACK) {
            tcp_abort(tsk, ECONNREFUSED);
            tx.flags |= TCP_TX_UNLINK;
        }
        goto commit;
    }

    if ((hdr->flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
        uint16_t peer_mss = tcp_rcv_mss(hdr, hlen);

        if (peer_mss < tsk->mss)
            tsk->mss = peer_mss;
        tsk->cong_window = 4U * tsk->mss;
        tsk->recv_next = seq + 1U;
        tcp_conn_estab(tsk, seq, ack, ntohs(hdr->window));
        wake_up_all_locked(&tsk->wq);
        tcp_xmit_data(tsk, &tx);
        if (list_empty(&tx.q))
            tcp_xmit_ctrl(tsk, &tx, tsk->send_next, TCP_ACK);
    }

commit:
    tcp_tx_commit(tsk, &tx, flags);
}

static void tcp_rcv_state(struct tcpsock *tsk, struct netbuff *nb,
                          const struct tcphdr *hdr, uint32_t seg_len)
{
    struct tcp_tx tx = TCP_TX_INIT(tx);
    uint32_t seq = ntohl(hdr->seq);
    uint32_t end_seq = seq + seg_len + ((hdr->flags & TCP_FIN) ? 1U : 0U);
    bool need_ack = false;
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    if (tcp_state_in(tsk, TCPF_CLOSED | TCPF_LISTEN | TCPF_SYN_SENT)) {
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        netbuff_free(nb);
        return;
    }

    if (tsk->state == TCP_TIME_WAIT) {
        tcp_rcv_timewait(tsk, hdr, seg_len, &tx);
        goto commit;
    }

    if (tsk->state == TCP_SYN_RCVD && (hdr->flags & TCP_SYN) &&
        !(hdr->flags & (TCP_ACK | TCP_RST)) && seq == tsk->recv_next - 1U) {
        tsk->tcp_flags &= ~TCP_F_RTT_ACTIVE;
        tcp_xmit_ctrl(tsk, &tx, tsk->send_unacked, TCP_SYN | TCP_ACK);
        goto commit;
    }

    if (!tcp_rcv_seq_ok(tsk, seq, end_seq, seg_len)) {
        if (!(hdr->flags & TCP_RST))
            tcp_xmit_ctrl(tsk, &tx, tsk->send_next, TCP_ACK);
        goto commit;
    }

    if (hdr->flags & (TCP_RST | TCP_SYN)) {
        int err = (tsk->state == TCP_SYN_RCVD && (hdr->flags & TCP_RST))
                      ? ECONNREFUSED
                      : ECONNRESET;

        if ((hdr->flags & TCP_SYN) && !(hdr->flags & TCP_RST))
            tcp_xmit_ctrl(tsk, &tx, tsk->send_next, TCP_RST);
        if (tsk->state == TCP_SYN_RCVD)
            tx.flags |= TCP_TX_DETACH;
        tcp_abort(tsk, err);
        tx.flags |= TCP_TX_UNLINK;
        goto commit;
    }

    if (!(hdr->flags & TCP_ACK))
        goto commit;

    if (!tcp_rcv_ack(tsk, hdr, seg_len, &tx))
        goto commit;

    if (!tcp_rcv_data(tsk, &nb, hdr, seg_len, &tx, &need_ack))
        goto commit;

    tcp_xmit_data(tsk, &tx);
    if (need_ack && list_empty(&tx.q))
        tcp_xmit_ctrl(tsk, &tx, tsk->send_next, TCP_ACK);

commit:
    tcp_tx_commit(tsk, &tx, flags);
    if (nb)
        netbuff_free(nb);
}

static void tcp_rcv_rst(const struct tcphdr *hdr, uint32_t seg_len, __be32 src,
                        __be32 dst)
{
    struct tcp_segment rst = {
        .src_ip = dst,
        .src_port = hdr->dst,
        .dst_ip = src,
        .dst_port = hdr->src,
    };

    if (hdr->flags & TCP_RST)
        return;

    if (hdr->flags & TCP_ACK) {
        rst.seq = ntohl(hdr->ack);
        rst.flags = TCP_RST;
    } else {
        uint32_t inc = seg_len + ((hdr->flags & TCP_SYN) ? 1U : 0U) +
                       ((hdr->flags & TCP_FIN) ? 1U : 0U);

        rst.seq = 0;
        rst.ack = ntohl(hdr->seq) + inc;
        rst.flags = TCP_RST | TCP_ACK;
    }
    tcp_xmit_rst(&rst);
}

void tcp_rcv(struct netbuff *nb, __be32 src, __be32 dst)
{
    struct netbuff *nbuff __free(netbuff) = nb;
    const struct tcphdr *hdr;
    struct tcpsock *tsk;
    size_t total;
    size_t hlen;
    uint32_t seg_len;

    if (nbuff->pkt_type == NETBUFF_PKT_BROADCAST ||
        nbuff->pkt_type == NETBUFF_PKT_MULTICAST)
        return;

    total = netbuff_len(nbuff);
    if (total < TCP_HLEN_MIN)
        return;

    hdr = (const struct tcphdr *)nbuff->data;
    hlen = (size_t)hdr->doff * 4U;
    if (hlen < TCP_HLEN_MIN || hlen > total)
        return;
    if (inet_cksum_pseudo(src, dst, IPPROTO_TCP, hdr, total) != 0)
        return;

    seg_len = (uint32_t)(total - hlen);
    tsk = tcptable_lookup(src, hdr->src, dst, hdr->dst);
    if (!tsk) {
        tcp_rcv_rst(hdr, seg_len, src, dst);
        return;
    }

    if (READ_ONCE(tsk->state) == TCP_LISTEN) {
        tcp_rcv_listen(tsk, hdr, hlen, src, dst);
        sock_put(&tsk->sk);
        return;
    }

    if (READ_ONCE(tsk->state) == TCP_SYN_SENT) {
        tcp_rcv_synsent(tsk, hdr, hlen);
        sock_put(&tsk->sk);
        return;
    }

    netbuff_pull(nbuff, hlen);
    tcp_rcv_state(tsk, move(nbuff), hdr, seg_len);
    sock_put(&tsk->sk);
}
