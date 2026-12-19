#ifndef _NUVIX_NET_UDP_H
#define _NUVIX_NET_UDP_H

#include <nuvix/assert.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/netbuff.h>

struct sock;

struct udphdr {
    __be16 src;
    __be16 dst;
    __be16 len;
    __be16 csum;
} __packed;

static_assert(sizeof(struct udphdr) == 8, "invalid udp_hdr layout");

struct sock *udpsock_create(void);
void udp_rcv(struct netbuff *nb, __be32 src, __be32 dst);

#endif /* _NUVIX_NET_UDP_H */
