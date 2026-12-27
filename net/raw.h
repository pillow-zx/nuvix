#ifndef _NUVIX_NET_RAW_H
#define _NUVIX_NET_RAW_H

#include <nuvix/byteorder.h>
#include <nuvix/ctypes.h>
#include <nuvix/netbuff.h>

struct sock;

struct sock *rawsock_create(uint8_t proto);
bool raw_rcv(const struct netbuff *nb, __be32 src, __be32 dst, uint8_t proto);

#endif /* _NUVIX_NET_RAW_H */
