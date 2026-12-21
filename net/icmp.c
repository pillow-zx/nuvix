#include <nuvix/alloc.h>
#include <nuvix/math.h>
#include <nuvix/netdev.h>
#include <nuvix/string.h>

#include "icmp.h"
#include "inet.h"
#include "ipv4.h"
#include "route.h"

static void icmp_echo_reply(const struct netbuff *req, __be32 src, __be32 dst)
{
    size_t len = netbuff_len(req);
    struct routeresult rt;
    struct netbuff *reply;
    struct icmphdr *hdr;

    if (route_lookup(src, &rt) || rt.type == RT_BROADCAST)
        return;

    reply = netbuff_alloc(ETH_HLEN + IPV4_HLEN_MIN + len, ALLOC_NOWAIT);
    if (!reply)
        return;

    netbuff_reserve(reply, ETH_HLEN + IPV4_HLEN_MIN);
    hdr = netbuff_put(reply, len);

    memcpy(hdr, req->data, len);
    hdr->type = ICMP_ECHOREPLY;
    hdr->code = 0;
    hdr->csum = 0;
    hdr->csum = inet_cksum(hdr, len);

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
    if (hdr->type == ICMP_ECHO && hdr->code == 0)
        icmp_echo_reply(nb, src, dst);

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
    if (quote < IPV4_HLEN_MIN)
        return;

    if (route_lookup(oip->src, &rt) || rt.type == RT_BROADCAST)
        return;

    len = sizeof(*hdr) + quote;
    reply = netbuff_alloc(ETH_HLEN + IPV4_HLEN_MIN + len, ALLOC_NOWAIT);
    if (!reply)
        return;

    netbuff_reserve(reply, ETH_HLEN + IPV4_HLEN_MIN);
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
