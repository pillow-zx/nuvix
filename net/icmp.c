#include <nuvix/alloc.h>
#include <nuvix/math.h>
#include <nuvix/netdev.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/time.h>

#include "icmp.h"
#include "inet.h"
#include "ipv4.h"
#include "route.h"

#define ICMP_ERR_PPS_LIMIT 10U

static struct {
    DECLARE_SPINLOCK(lock);
    uint64_t last;
    unsigned int count;
} icmp_err_rl = {
    .lock = SPINLOCK_INITIALIZER,
};

static bool icmp_err_allow(void)
{
    uint64_t window = time_ticks_from_ms(MSEC_PER_SEC);
    uint64_t now;
    unsigned long flags;
    bool allow = false;

    if (!window)
        return true;

    spin_lock_irqsave(&icmp_err_rl.lock, flags);
    now = time_read();
    if (!icmp_err_rl.last || now - icmp_err_rl.last >= window) {
        icmp_err_rl.last = now;
        icmp_err_rl.count = 1;
        allow = true;
    } else if (icmp_err_rl.count < ICMP_ERR_PPS_LIMIT) {
        icmp_err_rl.count++;
        allow = true;
    }
    spin_unlock_irqrestore(&icmp_err_rl.lock, flags);
    return allow;
}

static void icmp_echo_reply(struct netbuff *nb, __be32 src, __be32 dst)
{
    size_t len = netbuff_len(nb);
    struct routeresult rt;
    struct netbuff *reply;
    struct icmphdr *hdr;
    uint32_t sum;

    if (route_lookup(src, &rt) || rt.type == RT_BROADCAST) {
        netbuff_free(nb);
        return;
    }

    if (refcount_read(&nb->ref) == 1 &&
        netbuff_headroom(nb) >= ETH_HLEN + IPV4_HLEN_MIN) {
        reply = nb;
    } else {
        reply = netbuff_alloc(NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN + len,
                              ALLOC_NOWAIT);
        if (!reply) {
            netbuff_free(nb);
            return;
        }
        netbuff_reserve(reply, NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN);
        memcpy(netbuff_put(reply, len), nb->data, len);
        netbuff_free(nb);
    }

    hdr = (struct icmphdr *)reply->data;
    hdr->type = ICMP_ECHOREPLY;
    hdr->code = 0;
    sum = ntohs(hdr->csum) + ((ICMP_ECHO - ICMP_ECHOREPLY) << 8);
    sum = (sum & 0xffffU) + (sum >> 16);
    hdr->csum = htons((uint16_t)sum);

    ipv4_xmit(reply, &rt, dst, src, IPPROTO_ICMP);
}

void icmp_rcv(struct netbuff *nb, __be32 src, __be32 dst)
{
    const struct icmphdr *hdr;
    size_t len = netbuff_len(nb);

    if (nb->pkt_type == NETBUFF_PKT_BROADCAST ||
        nb->pkt_type == NETBUFF_PKT_MULTICAST || len < sizeof(*hdr))
        goto out;
    if (inet_cksum(nb->data, len) != 0)
        goto out;

    hdr = (const struct icmphdr *)nb->data;
    if (hdr->type == ICMP_ECHO && hdr->code == 0) {
        icmp_echo_reply(nb, src, dst);
        return;
    }

out:
    netbuff_free(nb);
}

void icmp_unreach(const struct netbuff *nb, const struct ipv4hdr *oip,
                  size_t olen, uint8_t code)
{
    struct routeresult rt;
    struct netbuff *reply;
    struct icmphdr *hdr;
    size_t ihl;
    size_t quote;
    size_t len;

    if ((nb->pkt_type != NETBUFF_PKT_HOST &&
         nb->pkt_type != NETBUFF_PKT_LOOPBACK) ||
        oip->protocol == IPPROTO_ICMP)
        return;

    ihl = (size_t)oip->ihl * 4U;
    quote = MIN(olen, ihl + 8U);
    if (quote < IPV4_HLEN_MIN || !icmp_err_allow())
        return;

    if (route_lookup(oip->src, &rt) || rt.type == RT_BROADCAST)
        return;

    len = sizeof(*hdr) + quote;
    reply = netbuff_alloc(NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN + len,
                          ALLOC_NOWAIT);
    if (!reply)
        return;

    netbuff_reserve(reply, NET_IP_ALIGN + ETH_HLEN + IPV4_HLEN_MIN);
    hdr = netbuff_put(reply, len);

    hdr->type = ICMP_DEST_UNREACH;
    hdr->code = code;
    hdr->csum = 0;
    hdr->id = 0;
    hdr->seq = 0;
    memcpy(hdr + 1, oip, quote);
    hdr->csum = inet_cksum(hdr, len);

    ipv4_xmit(reply, &rt, oip->dst, oip->src, IPPROTO_ICMP);
}
