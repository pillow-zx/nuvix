#include <nuvix/alloc.h>
#include <nuvix/byteorder.h>
#include <nuvix/math.h>
#include <nuvix/netdev.h>
#include <nuvix/spinlock.h>
#include <nuvix/time.h>

#include "inet.h"
#include "ipv4.h"
#include "route.h"
#include "tcp.h"

uint16_t tcp_xmit_mss(const struct routeresult *rt)
{
    uint32_t mtu = READ_ONCE(rt->dev->mtu);

    if (mtu <= IPV4_HLEN_MIN + TCP_HLEN_MIN)
        return TCP_MSS_MIN;
    return (uint16_t)CLAMP(mtu - IPV4_HLEN_MIN - TCP_HLEN_MIN, TCP_MSS_MIN,
                           TCP_MSS_MAX);
}

struct netbuff *tcp_seg_alloc(const struct tcp_segment *seg,
                              const struct tcp_ring *ring, uint32_t off,
                              uint32_t len)
{
    size_t hlen = TCP_HLEN_MIN + (seg->mss ? TCP_OPT_MSS_LEN : 0);
    size_t total = hlen + len;
    struct netbuff *nb;
    struct tcphdr *hdr;
    uint8_t *opt;

    nb = netbuff_alloc(NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN + total,
                       ALLOC_NOWAIT);
    if (!nb)
        return NULL;

    netbuff_reserve(nb, NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN);
    hdr = netbuff_put(nb, total);
    hdr->src = seg->src_port;
    hdr->dst = seg->dst_port;
    hdr->seq = htonl(seg->seq);
    hdr->ack = htonl(seg->ack);
    hdr->res1 = 0;
    hdr->doff = (uint8_t)(hlen / 4U);
    hdr->flags = seg->flags;
    hdr->window = htons(seg->window);
    hdr->csum = 0;
    hdr->urg_ptr = 0;

    opt = (uint8_t *)hdr + TCP_HLEN_MIN;
    if (seg->mss) {
        opt[0] = TCP_OPT_MSS;
        opt[1] = TCP_OPT_MSS_LEN;
        opt[2] = (uint8_t)(seg->mss >> 8);
        opt[3] = (uint8_t)(seg->mss & 0xffU);
        opt += TCP_OPT_MSS_LEN;
    }

    if (len)
        tcp_ring_peek(ring, off, opt, len);

    hdr->csum =
        inet_cksum_pseudo(seg->src_ip, seg->dst_ip, IPPROTO_TCP, hdr, total);
    return nb;
}

void tcp_xmit_q(struct list_head *q, __be32 src_ip, __be32 dst_ip)
{
    struct routeresult rt;
    struct netbuff *nb;
    struct netbuff *next;

    if (list_empty(q))
        return;

    if (route_lookup(dst_ip, &rt) != 0) {
        list_for_each_entry_safe (nb, next, q, node) {
            list_del_init(&nb->node);
            netbuff_free(nb);
        }
        return;
    }

    list_for_each_entry_safe (nb, next, q, node) {
        list_del_init(&nb->node);
        ipv4_xmit(nb, &rt, src_ip, dst_ip, IPPROTO_TCP);
    }
}

void tcp_xmit_rst(const struct tcp_segment *seg)
{
    struct list_head q = LIST_INIT_HEAD(q);
    struct netbuff *nb = tcp_seg_alloc(seg, NULL, 0, 0);

    if (!nb)
        return;

    list_add_tail(&nb->node, &q);
    tcp_xmit_q(&q, seg->src_ip, seg->dst_ip);
}

void tcp_xmit_ctrl(struct tcpsock *tsk, struct tcp_tx *tx, uint32_t seq,
                   uint8_t flags)
{
    struct tcp_segment seg = tcp_seg_init(tsk, seq, flags);
    struct netbuff *nb;

    assert_spin_locked(&tsk->wq.lock);
    nb = tcp_seg_alloc(&seg, NULL, 0, 0);
    if (nb)
        list_add_tail(&nb->node, &tx->q);
}

void tcp_xmit_retrans(struct tcpsock *tsk, struct tcp_tx *tx)
{
    uint32_t in_flight = tsk->send_max - tsk->send_unacked;
    uint32_t data_in_flight = MIN(tsk->send_buf.len, in_flight);
    uint32_t seg_len = MIN(data_in_flight, (uint32_t)tsk->mss);
    bool fin_in_flight =
        (tsk->tcp_flags & TCP_F_FIN_QUEUED) && in_flight > tsk->send_buf.len;
    uint8_t flags = TCP_ACK;
    struct tcp_segment seg;
    struct netbuff *nb;

    assert_spin_locked(&tsk->wq.lock);
    tsk->slow_start_thresh = MAX(in_flight / 2U, 2U * tsk->mss);
    tsk->cong_window = tsk->slow_start_thresh;
    tsk->cong_acked = 0;
    tsk->tcp_flags &= ~TCP_F_RTT_ACTIVE;

    if (fin_in_flight && seg_len == tsk->send_buf.len)
        flags |= TCP_FIN;
    if (!seg_len && !(flags & TCP_FIN))
        return;

    seg = tcp_seg_init(tsk, tsk->send_unacked, flags);
    nb = tcp_seg_alloc(&seg, &tsk->send_buf, 0, seg_len);
    if (nb)
        list_add_tail(&nb->node, &tx->q);
}

void tcp_xmit_data(struct tcpsock *tsk, struct tcp_tx *tx)
{
    uint32_t effective_window;
    uint32_t in_flight;
    bool was_idle;
    bool sent = false;

    assert_spin_locked(&tsk->wq.lock);
    if (!tcp_state_in(tsk, TCPF_CAN_XMIT))
        return;

    effective_window = MIN(tsk->peer_window, tsk->cong_window);
    in_flight = tsk->send_next - tsk->send_unacked;
    was_idle = (in_flight == 0);

    for (;;) {
        uint32_t unsent = (in_flight < tsk->send_buf.len)
                              ? (tsk->send_buf.len - in_flight)
                              : 0;
        uint32_t window_left =
            (in_flight < effective_window) ? (effective_window - in_flight) : 0;
        uint32_t seg_len = MIN(unsent, MIN(window_left, (uint32_t)tsk->mss));
        bool fin_unsent = (tsk->tcp_flags & TCP_F_FIN_QUEUED) &&
                          in_flight <= tsk->send_buf.len;
        bool send_fin = false;
        struct tcp_segment seg;
        struct netbuff *nb;
        uint8_t flags;

        if (fin_unsent && seg_len == unsent &&
            (seg_len < window_left || (seg_len == 0 && in_flight == 0)))
            send_fin = true;

        if (!seg_len && !send_fin)
            break;

        flags = TCP_ACK;
        if (seg_len && seg_len == unsent)
            flags |= TCP_PSH;
        if (send_fin)
            flags |= TCP_FIN;

        seg = tcp_seg_init(tsk, tsk->send_next, flags);
        nb = tcp_seg_alloc(&seg, &tsk->send_buf, in_flight, seg_len);
        if (!nb)
            break;

        list_add_tail(&nb->node, &tx->q);
        sent = true;
        tsk->send_next += seg_len + (send_fin ? 1U : 0U);
        in_flight += seg_len + (send_fin ? 1U : 0U);

        if (tcp_seq_after(tsk->send_next, tsk->send_max)) {
            tsk->send_max = tsk->send_next;
            if (!(tsk->tcp_flags & TCP_F_RTT_ACTIVE) && !tsk->retries) {
                tsk->tcp_flags |= TCP_F_RTT_ACTIVE;
                tsk->rtt_probe_seq = tsk->send_next;
                tsk->rtt_start_ts = time_read();
            }
        }
    }

    if (tsk->send_unacked != tsk->send_max) {
        if (was_idle && sent)
            tcp_tmr_set(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);
        else
            tcp_tmr_start(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);
    } else if (tsk->send_buf.len > 0 && tsk->peer_window == 0) {
        tcp_tmr_start(tsk, TCP_TMR_PERSIST, tsk->rexmit_ticks);
    } else if (tcp_send_queued(tsk) > 0) {
        tcp_tmr_start(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);
    }
}
