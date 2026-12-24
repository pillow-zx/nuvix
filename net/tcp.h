#ifndef _NUVIX_NET_TCP_H
#define _NUVIX_NET_TCP_H

#include <nuvix/assert.h>
#include <nuvix/byteorder.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/list.h>
#include <nuvix/math.h>
#include <nuvix/netbuff.h>
#include <nuvix/wait.h>
#include <nuvix/workqueue.h>

#include "sock.h"

#define TCP_HLEN_MIN      20U

#define TCP_FIN           (1U << 0)
#define TCP_SYN           (1U << 1)
#define TCP_RST           (1U << 2)
#define TCP_PSH           (1U << 3)
#define TCP_ACK           (1U << 4)
#define TCP_URG           (1U << 5)

#define TCP_OPT_EOL       0U
#define TCP_OPT_NOP       1U
#define TCP_OPT_MSS       2U
#define TCP_OPT_MSS_LEN   4U

#define TCP_PORT_MIN      49152U
#define TCP_PORT_MAX      65535U

#define TCP_MSS_MIN       28U
#define TCP_MSS_DEFAULT   536U
#define TCP_MSS_MAX       1460U

#define TCP_RING_DEFAULT  (16U * 1024U)
#define TCP_RING_MAX      (64U * 1024U)

#define TCP_REORDER_MAX   32U
#define TCP_SYN_QUEUE_MAX 64U

#define TCP_RTO_INIT_MS   250U
#define TCP_RTO_MIN_MS    200U
#define TCP_RTO_MAX_MS    60000U
#define TCP_TIMEWAIT_MS   10000U
#define TCP_FINWAIT2_MS   30000U
#define TCP_MAX_RETRIES   8U

#define TCP_F_BOUND_IP    (1U << 0)
#define TCP_F_SHUT_RD     (1U << 1)
#define TCP_F_SHUT_WR     (1U << 2)
#define TCP_F_FIN_QUEUED  (1U << 3)
#define TCP_F_RTT_ACTIVE  (1U << 4)
#define TCP_F_ORPHAN      (1U << 5)

#define TCP_TX_UNLINK     (1U << 0)
#define TCP_TX_ACCEPT     (1U << 1)
#define TCP_TX_DETACH     (1U << 2)

struct routeresult;

struct tcphdr {
    __be16 src;
    __be16 dst;
    __be32 seq;
    __be32 ack;
#if defined(__LITTLE_ENDIAN)
    __u8 res1 : 4;
    __u8 doff : 4;
#elif defined(__BIG_ENDIAN)
    __u8 doff : 4;
    __u8 res1 : 4;
#else
#error "Please fix <nuvix/byteorder.h>"
#endif
    __u8 flags;
    __be16 window;
    __be16 csum;
    __be16 urg_ptr;
} __packed;

static_assert(sizeof(struct tcphdr) == TCP_HLEN_MIN, "invalid tcp_hdr layout");

enum tcp_state {
    TCP_CLOSED = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_CLOSING,
    TCP_LAST_ACK,
    TCP_TIME_WAIT,
};

#define TCPF_CLOSED      (1U << TCP_CLOSED)
#define TCPF_LISTEN      (1U << TCP_LISTEN)
#define TCPF_SYN_SENT    (1U << TCP_SYN_SENT)
#define TCPF_SYN_RCVD    (1U << TCP_SYN_RCVD)
#define TCPF_ESTABLISHED (1U << TCP_ESTABLISHED)
#define TCPF_FIN_WAIT_1  (1U << TCP_FIN_WAIT_1)
#define TCPF_FIN_WAIT_2  (1U << TCP_FIN_WAIT_2)
#define TCPF_CLOSE_WAIT  (1U << TCP_CLOSE_WAIT)
#define TCPF_CLOSING     (1U << TCP_CLOSING)
#define TCPF_LAST_ACK    (1U << TCP_LAST_ACK)
#define TCPF_TIME_WAIT   (1U << TCP_TIME_WAIT)

#define TCPF_CAN_XMIT                                                          \
    (TCPF_ESTABLISHED | TCPF_CLOSE_WAIT | TCPF_FIN_WAIT_1 | TCPF_CLOSING |     \
     TCPF_LAST_ACK)
#define TCPF_CAN_RCV  (TCPF_ESTABLISHED | TCPF_FIN_WAIT_1 | TCPF_FIN_WAIT_2)
#define TCPF_CAN_SEND (TCPF_ESTABLISHED | TCPF_CLOSE_WAIT)

enum tcp_tmr {
    TCP_TMR_NONE = 0,
    TCP_TMR_RETRANS,
    TCP_TMR_PERSIST,
    TCP_TMR_TIMEWAIT,
    TCP_TMR_FINWAIT2,
};

struct tcp_reorder {
    uint32_t seq;
    uint32_t end_seq;
    uint8_t flags;
};

static_assert(sizeof(struct tcp_reorder) <= sizeof(((struct netbuff *)0)->cb),
              "tcp_reorder_meta exceeds netbuff cb");

struct tcp_segment {
    __be32 src_ip;
    __be16 src_port;
    __be32 dst_ip;
    __be16 dst_port;
    uint32_t seq;
    uint32_t ack;
    uint16_t window;
    uint16_t mss;
    uint8_t flags;
};

struct tcp_tx {
    struct list_head q;
    uint8_t flags;
};

#define TCP_TX_INIT(name)                                                      \
    {                                                                          \
        .q = LIST_INIT_HEAD((name).q),                                         \
        .flags = 0,                                                            \
    }

struct tcp_ring {
    uint8_t *buf;
    uint32_t cap;
    uint32_t head;
    uint32_t len;
};

struct tcpsock {
    struct sock sk;

    struct list_head table_node;
    struct list_head reap_node;

    struct wait_queue wq;

    enum tcp_state state;
    uint16_t tcp_flags;
    uint16_t mss;
    uint16_t reorder_count;
    uint8_t dup_acks;
    uint8_t retries;
    uint8_t timer_kind;

    __be32 local_ip;
    __be16 local_port;
    __be32 peer_ip;
    __be16 peer_port;

    uint32_t send_unacked;
    uint32_t send_next;
    uint32_t send_max;
    uint32_t peer_window;
    uint32_t win_update_seq;
    uint32_t win_update_ack;
    uint32_t cong_window;
    uint32_t slow_start_thresh;
    uint32_t cong_acked;

    uint32_t recv_next;
    struct list_head reorder_queue;

    struct tcp_ring send_buf;
    struct tcp_ring recv_buf;

    struct tcpsock *parent;
    struct list_head accept_node;
    struct list_head syn_queue;
    struct list_head accept_queue;
    uint32_t backlog;
    uint32_t syn_count;
    uint32_t accept_count;

    struct work_timeout timer;
    uint64_t timer_deadline;
    uint64_t srtt;
    uint64_t rttvar;
    uint64_t rexmit_ticks;
    uint64_t rtt_start_ts;
    uint32_t rtt_probe_seq;
};

static inline struct tcpsock *to_tcpsock(struct sock *sk)
{
    return container_of(sk, struct tcpsock, sk);
}

static inline bool tcp_seq_before(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

static inline bool tcp_seq_before_eq(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) <= 0;
}

static inline bool tcp_seq_after(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) > 0;
}

static inline bool tcp_seq_after_eq(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) >= 0;
}

static inline bool tcp_state_in(const struct tcpsock *tsk, uint32_t mask)
{
    return ((1U << tsk->state) & mask) != 0;
}

static inline uint32_t tcp_ring_space(const struct tcp_ring *r)
{
    return r->cap - r->len;
}

static inline uint32_t tcp_send_queued(const struct tcpsock *tsk)
{
    return tsk->send_buf.len + ((tsk->tcp_flags & TCP_F_FIN_QUEUED) ? 1U : 0U);
}

static inline uint16_t tcp_rcv_win(const struct tcpsock *tsk)
{
    uint32_t space = tsk->recv_buf.buf ? tcp_ring_space(&tsk->recv_buf) : 0;

    return (uint16_t)MIN(space, 0xffffU);
}

static inline struct tcp_segment tcp_seg_init(const struct tcpsock *tsk,
                                              uint32_t seq, uint8_t flags)
{
    return (struct tcp_segment){
        .src_ip = tsk->local_ip,
        .src_port = tsk->local_port,
        .dst_ip = tsk->peer_ip,
        .dst_port = tsk->peer_port,
        .seq = seq,
        .ack = (flags & TCP_ACK) ? tsk->recv_next : 0,
        .window = (flags & TCP_RST) ? 0 : tcp_rcv_win(tsk),
        .mss = (flags & TCP_SYN) ? tsk->mss : 0,
        .flags = flags,
    };
}

struct sock *tcpsock_create(void);
void tcp_rcv(struct netbuff *nb, __be32 src, __be32 dst);

int tcp_ring_alloc(struct tcp_ring *r, uint32_t cap, unsigned long alloc_flags);
void tcp_ring_free(struct tcp_ring *r);
uint32_t tcp_ring_write(struct tcp_ring *r, const uint8_t *src, uint32_t len);
uint32_t tcp_ring_peek(const struct tcp_ring *r, uint32_t off, uint8_t *dst, uint32_t len);
uint32_t tcp_ring_consume(struct tcp_ring *r, uint32_t len);
uint32_t tcp_ring_read(struct tcp_ring *r, uint8_t *dst, uint32_t len);

void tcp_sock_init(struct tcpsock *tsk);
void tcp_conn_init(struct tcpsock *tsk, uint32_t init_seq, uint16_t mss, enum tcp_state state);

uint32_t tcp_random_seq(void);
void tcp_abort(struct tcpsock *tsk, int err);
void tcp_tx_commit(struct tcpsock *tsk, struct tcp_tx *tx, unsigned long irqflags);

bool tcptable_add(struct tcpsock *child, struct tcp_tx *tx);
void tcptable_del(struct tcpsock *tsk);
struct tcpsock *tcptable_lookup(__be32 sip, __be16 sport, __be32 dip, __be16 dport);

void tcp_child_detach(struct tcpsock *child);
void tcp_child_accept(struct tcpsock *child);

uint16_t tcp_xmit_mss(const struct routeresult *rt);
struct netbuff *tcp_seg_alloc(const struct tcp_segment *seg,
                              const struct tcp_ring *ring, uint32_t off,
                              uint32_t len);

void tcp_xmit_q(struct list_head *q, __be32 src_ip, __be32 dst_ip);
void tcp_xmit_rst(const struct tcp_segment *seg);
void tcp_xmit_ctrl(struct tcpsock *tsk, struct tcp_tx *tx, uint32_t seq, uint8_t flags);
void tcp_xmit_data(struct tcpsock *tsk, struct tcp_tx *tx);
void tcp_xmit_retrans(struct tcpsock *tsk, struct tcp_tx *tx);

void tcp_rtt_update(struct tcpsock *tsk, uint64_t sample);
void tcp_rto_reset(struct tcpsock *tsk);
void tcp_rto_backoff(struct tcpsock *tsk);
void tcp_tmr_set(struct tcpsock *tsk, enum tcp_tmr kind, uint64_t delay);
void tcp_tmr_start(struct tcpsock *tsk, enum tcp_tmr kind, uint64_t delay);
void tcp_tmr_stop(struct tcpsock *tsk);
void tcp_tmr_fn(struct work *work);

void tcp_ooo_clear(struct tcpsock *tsk);

#endif /* _NUVIX_NET_TCP_H */
