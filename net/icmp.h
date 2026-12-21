#ifndef _NUVIX_NET_ICMP_H
#define _NUVIX_NET_ICMP_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/netbuff.h>

#define ICMP_ECHOREPLY    0U
#define ICMP_DEST_UNREACH 3U
#define ICMP_ECHO         8U

#define ICMP_PROT_UNREACH 2U
#define ICMP_PORT_UNREACH 3U

struct ipv4hdr;

struct icmphdr {
    __u8 type;
    __u8 code;
    __be16 csum;
    __be16 id;
    __be16 seq;
} __packed;

static_assert(sizeof(struct icmphdr) == 8, "invalid icmp_hdr layout");

void icmp_rcv(struct netbuff *nb, __be32 src, __be32 dst);
void icmp_unreach(const struct netbuff *nb, const struct ipv4hdr *oip,
                  size_t olen, uint8_t code);

#endif /* _NUVIX_NET_ICMP_H */
