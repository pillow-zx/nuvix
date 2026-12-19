#ifndef _NUVIX_NET_ETH_H
#define _NUVIX_NET_ETH_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/netdev.h>

#define ETH_P_IP  0x0800U
#define ETH_P_ARP 0x0806U

struct ethhdr {
    __u8 dst[ETH_ALEN];
    __u8 src[ETH_ALEN];
    __be16 type;
} __packed;

static_assert(sizeof(struct ethhdr) == ETH_HLEN, "invalid eth_hdr layout");

extern const uint8_t eth_broadcast[ETH_ALEN];

void eth_rcv(struct netbuff *nb);

int eth_xmit(struct netdev *dev, struct netbuff *nb, const uint8_t dst[ETH_ALEN], uint16_t type);

#endif /* _NUVIX_NET_ETH_H */
