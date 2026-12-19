#include <nuvix/alloc.h>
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

    if (route_lookup(src, &rt))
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
