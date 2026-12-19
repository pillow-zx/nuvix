#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/string.h>

#include "arp.h"
#include "eth.h"
#include "ipv4.h"

const uint8_t eth_broadcast[ETH_ALEN] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

void eth_rcv(struct netbuff *nb)
{
    struct ethhdr *hdr;
    unsigned int flags;
    uint16_t type;

    if (!nb->dev) {
        netbuff_free(nb);
        return;
    }

    flags = READ_ONCE(nb->dev->flags);
    if (!(flags & IFF_UP) || netbuff_len(nb) < sizeof(*hdr)) {
        netbuff_free(nb);
        return;
    }

    hdr = netbuff_pull(nb, sizeof(*hdr));
    if (flags & IFF_LOOPBACK)
        nb->pkt_type = NETBUFF_PKT_LOOPBACK;
    else if (memcmp(hdr->dst, nb->dev->mac, ETH_ALEN) == 0)
        nb->pkt_type = NETBUFF_PKT_HOST;
    else if (memcmp(hdr->dst, eth_broadcast, ETH_ALEN) == 0)
        nb->pkt_type = NETBUFF_PKT_BROADCAST;
    else {
        netbuff_free(nb);
        return;
    }

    type = ntohs(hdr->type);
    switch (type) {
    case ETH_P_ARP:
        arp_rcv(nb);
        break;
    case ETH_P_IP:
        ipv4_rcv(nb);
        break;
    default:
        netbuff_free(nb);
        break;
    }
}

int eth_xmit(struct netdev *dev, struct netbuff *nb,
             const uint8_t dst[ETH_ALEN], uint16_t type)
{
    struct ethhdr *hdr = netbuff_push(nb, sizeof(*hdr));

    if (!hdr) {
        netbuff_free(nb);
        return -ENOMEM;
    }

    memcpy(hdr->dst, dst, ETH_ALEN);
    memcpy(hdr->src, dev->mac, ETH_ALEN);
    hdr->type = htons(type);
    return netdev_xmit(dev, nb);
}
