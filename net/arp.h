#ifndef _NUVIX_NET_ARP_H
#define _NUVIX_NET_ARP_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/netdev.h>

#define ARP_HRD_ETHER    1U
#define ARP_HRD_LOOPBACK 772U
#define ARP_OP_REQ       1U
#define ARP_OP_REPLY     2U

struct arphdr {
    __be16 htype;
    __be16 ptype;
    __u8 hlen;
    __u8 plen;
    __be16 oper;
    __u8 sha[ETH_ALEN];
    __be32 spa;
    __u8 tha[ETH_ALEN];
    __be32 tpa;
} __packed;

static_assert(sizeof(struct arphdr) == 28, "invalid arp_hdr layout");

void arp_rcv(struct netbuff *nb);

int arp_xmit(struct netdev *dev, __be32 next_hop, struct netbuff *nb);

#endif /* _NUVIX_NET_ARP_H */
