#ifndef _NUVIX_NET_IPV4_H
#define _NUVIX_NET_IPV4_H

#include <nuvix/byteorder.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/netdev.h>

#define IPV4_HLEN_MIN    20U
#define IPV4_DF          0x4000U
#define IPV4_MF          0x2000U
#define IPV4_OFFMASK     0x1fffU

#define IPV4_TTL_DEFAULT 64U

#define IPV4_LOOPBACK    htonl(0x7f000001U)

struct ipv4hdr {
#if defined(__LITTLE_ENDIAN)
    __u8 ihl : 4;
    __u8 version : 4;
#elif defined(__BIG_ENDIAN)
    __u8 version : 4;
    __u8 ihl : 4;
#else
#error "Please fix <nuvix/byteorder.h>"
#endif
    __u8 tos;
    __be16 tot_len;
    __be16 id;
    __be16 frag_off;
    __u8 ttl;
    __u8 protocol;
    __be16 csum;
    __be32 src;
    __be32 dst;
} __packed;

static_assert(sizeof(struct ipv4hdr) == IPV4_HLEN_MIN,
              "invalid ipv4_hdr layout");

struct routeresult;

static inline bool ipv4_is_zeronet(__be32 addr)
{
    return (addr & htonl(0xff000000U)) == htonl(0x00000000U);
}

static inline bool ipv4_is_loopback(__be32 addr)
{
    return (addr & htonl(0xff000000U)) == htonl(0x7f000000U);
}

static inline bool ipv4_is_multicast(__be32 addr)
{
    return (addr & htonl(0xf0000000U)) == htonl(0xe0000000U);
}

static inline bool ipv4_is_lbcast(__be32 addr)
{
    return addr == htonl(0xffffffffU);
}

static inline bool ipv4_is_subnet_bcast(__be32 addr, __be32 ip, __be32 mask)
{
    if (!ip || !mask || mask == htonl(0xffffffffU))
        return false;
    return (addr & mask) == (ip & mask) && (addr | mask) == htonl(0xffffffffU);
}

static inline bool ipv4_valid(__be32 src, __be32 dev_ip, __be32 dev_mask,
                              bool local)
{
    if (ipv4_is_zeronet(src) || ipv4_is_multicast(src) || ipv4_is_lbcast(src) ||
        ipv4_is_subnet_bcast(src, dev_ip, dev_mask))
        return false;
    if (!local && (ipv4_is_loopback(src) || (dev_ip && src == dev_ip)))
        return false;
    return true;
}

void ipv4dev_get(const struct netdev *dev, __be32 *addr, __be32 *netmask);
__be32 ipv4dev_addr(const struct netdev *dev);
__be32 ipv4dev_netmask(const struct netdev *dev);
int ipv4dev_set_addr(struct netdev *dev, __be32 addr);
int ipv4dev_set_netmask(struct netdev *dev, __be32 netmask);
struct netdev *ipv4dev_find(__be32 addr);
struct netdev *ipv4dev_default(__be32 *addr);

void ipv4_rcv(struct netbuff *nb);
int ipv4_xmit(struct netbuff *nb, const struct routeresult *rt, __be32 src,
              __be32 dst, uint8_t proto);

#endif /* _NUVIX_NET_IPV4_H */
