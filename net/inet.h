#ifndef _NUVIX_NET_INET_H
#define _NUVIX_NET_INET_H

#include <nuvix/byteorder.h>
#include <nuvix/ctypes.h>

#define IPPROTO_ICMP 1U
#define IPPROTO_TCP  6U
#define IPPROTO_UDP  17U

static inline uint32_t inet_cksum_partial(const void *data, size_t len,
                                          uint32_t sum)
{
    const uint8_t *p = data;

    while (len >= 2) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len)
        sum += (uint32_t)p[0] << 8;
    return sum;
}

static inline __be16 __inet_cksum(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xffffU) + (sum >> 16);
    return htons((uint16_t)~sum);
}

static inline __be16 inet_cksum(const void *data, size_t len)
{
    return __inet_cksum(inet_cksum_partial(data, len, 0));
}

static inline __be16 inet_cksum_pseudo(__be32 src, __be32 dst, uint8_t proto,
                                       const void *data, size_t len)
{
    uint32_t s = ntohl(src);
    uint32_t d = ntohl(dst);
    uint32_t sum = (s >> 16) + (s & 0xffffU) + (d >> 16) + (d & 0xffffU) +
                   proto + (uint32_t)len;

    return __inet_cksum(inet_cksum_partial(data, len, sum));
}

#endif /* _NUVIX_NET_INET_H */
