#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/spinlock.h>
#include <nuvix/time.h>

#include "tcp.h"

void tcp_rto_reset(struct tcpsock *tsk)
{
    uint64_t rto_min = time_ticks_from_ms(TCP_RTO_MIN_MS);
    uint64_t rto_max = time_ticks_from_ms(TCP_RTO_MAX_MS);
    uint64_t rto;

    assert_spin_locked(&tsk->wq.lock);
    if (!tsk->srtt) {
        tsk->rexmit_ticks = time_ticks_from_ms(TCP_RTO_INIT_MS);
        return;
    }
    rto = (tsk->srtt >> 3) + MAX_T(uint64_t, 1, tsk->rttvar);
    tsk->rexmit_ticks = CLAMP(rto, rto_min, rto_max);
}

void tcp_rtt_update(struct tcpsock *tsk, uint64_t sample)
{
    assert_spin_locked(&tsk->wq.lock);
    if (!sample)
        sample = 1;

    if (!tsk->srtt) {
        tsk->srtt = sample << 3;
        tsk->rttvar = sample << 1;
    } else {
        int64_t err = (int64_t)sample - (int64_t)(tsk->srtt >> 3);
        uint64_t abs_err = err < 0 ? (uint64_t)(-err) : (uint64_t)err;

        tsk->srtt = (uint64_t)((int64_t)tsk->srtt + err);
        tsk->rttvar = tsk->rttvar - (tsk->rttvar >> 2) + abs_err;
    }

    tcp_rto_reset(tsk);
}

void tcp_rto_backoff(struct tcpsock *tsk)
{
    assert_spin_locked(&tsk->wq.lock);
    tsk->rexmit_ticks =
        MIN(tsk->rexmit_ticks * 2U, time_ticks_from_ms(TCP_RTO_MAX_MS));
}

void tcp_tmr_set(struct tcpsock *tsk, enum tcp_tmr kind, uint64_t delay)
{
    uint64_t deadline;

    assert_spin_locked(&tsk->wq.lock);
    if (check_add_overflow(time_read(), delay, &deadline))
        deadline = UINT64_MAX;
    tsk->timer_kind = (uint8_t)kind;
    tsk->timer_deadline = deadline;
    workqueue_requeue_timeout(syswq, &tsk->timer, delay);
}

void tcp_tmr_start(struct tcpsock *tsk, enum tcp_tmr kind, uint64_t delay)
{
    assert_spin_locked(&tsk->wq.lock);
    if (tsk->timer_kind != (uint8_t)kind || !tsk->timer_deadline)
        tcp_tmr_set(tsk, kind, delay);
}

void tcp_tmr_stop(struct tcpsock *tsk)
{
    assert_spin_locked(&tsk->wq.lock);
    tsk->timer_kind = TCP_TMR_NONE;
    tsk->timer_deadline = 0;
}

static void tcp_tmr_syn(struct tcpsock *tsk, struct tcp_tx *tx)
{
    uint8_t ctrl = (tsk->state == TCP_SYN_SENT) ? TCP_SYN : (TCP_SYN | TCP_ACK);

    if (++tsk->retries > TCP_MAX_RETRIES) {
        if (tsk->state == TCP_SYN_RCVD)
            tx->flags |= TCP_TX_DETACH;
        tcp_abort(tsk, ETIMEDOUT);
        tx->flags |= TCP_TX_UNLINK;
        return;
    }

    tcp_rto_backoff(tsk);
    tsk->tcp_flags &= ~TCP_F_RTT_ACTIVE;
    tcp_xmit_ctrl(tsk, tx, tsk->send_unacked, ctrl);
    tcp_tmr_set(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);
}

static void tcp_tmr_persist(struct tcpsock *tsk, struct tcp_tx *tx)
{
    if (!tsk->send_buf.len || tsk->send_unacked != tsk->send_max)
        return;
    if (tsk->peer_window > 0) {
        tcp_xmit_data(tsk, tx);
        return;
    }
    if ((tsk->tcp_flags & TCP_F_ORPHAN) && ++tsk->retries > TCP_MAX_RETRIES) {
        tcp_abort(tsk, ETIMEDOUT);
        tx->flags |= TCP_TX_UNLINK;
        return;
    }

    tcp_xmit_ctrl(tsk, tx, tsk->send_unacked - 1U, TCP_ACK);
    tcp_rto_backoff(tsk);
    tcp_tmr_set(tsk, TCP_TMR_PERSIST, tsk->rexmit_ticks);
}

static void tcp_tmr_rto(struct tcpsock *tsk, struct tcp_tx *tx)
{
    uint32_t in_flight = tsk->send_max - tsk->send_unacked;

    if (!in_flight) {
        if (tcp_send_queued(tsk) > 0) {
            tcp_xmit_data(tsk, tx);
            if (list_empty(&tx->q))
                tcp_tmr_set(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);
        }
        return;
    }

    if (++tsk->retries > TCP_MAX_RETRIES) {
        tcp_abort(tsk, ETIMEDOUT);
        tx->flags |= TCP_TX_UNLINK;
        return;
    }

    tsk->slow_start_thresh = MAX(in_flight / 2U, 2U * tsk->mss);
    tsk->cong_window = tsk->mss;
    tsk->cong_acked = 0;
    tsk->dup_acks = 0;
    tsk->tcp_flags &= ~TCP_F_RTT_ACTIVE;
    tsk->send_next = tsk->send_unacked;
    tcp_rto_backoff(tsk);
    tcp_xmit_data(tsk, tx);
    if (list_empty(&tx->q) && tsk->send_buf.len > 0 && tsk->peer_window == 0)
        tcp_xmit_ctrl(tsk, tx, tsk->send_unacked - 1U, TCP_ACK);
    tcp_tmr_set(tsk, TCP_TMR_RETRANS, tsk->rexmit_ticks);
}

void tcp_tmr_fn(struct work *work)
{
    struct work_timeout *twork = container_of(work, struct work_timeout, work);
    struct tcpsock *tsk = container_of(twork, struct tcpsock, timer);
    struct tcp_tx tx = TCP_TX_INIT(tx);
    enum tcp_tmr kind;
    unsigned long flags;

    spin_lock_irqsave(&tsk->wq.lock, flags);
    kind = (enum tcp_tmr)tsk->timer_kind;
    if (kind == TCP_TMR_NONE || !tsk->timer_deadline ||
        time_read() < tsk->timer_deadline) {
        spin_unlock_irqrestore(&tsk->wq.lock, flags);
        return;
    }
    tcp_tmr_stop(tsk);

    switch (kind) {
    case TCP_TMR_TIMEWAIT:
    case TCP_TMR_FINWAIT2:
        tcp_abort(tsk, 0);
        tx.flags |= TCP_TX_UNLINK;
        break;
    case TCP_TMR_RETRANS:
        if (tcp_state_in(tsk, TCPF_SYN_SENT | TCPF_SYN_RCVD))
            tcp_tmr_syn(tsk, &tx);
        else
            tcp_tmr_rto(tsk, &tx);
        break;
    case TCP_TMR_PERSIST:
        tcp_tmr_persist(tsk, &tx);
        break;
    case TCP_TMR_NONE:
        break;
    }

    tcp_tx_commit(tsk, &tx, flags);
}
