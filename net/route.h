#ifndef _NUVIX_NET_ROUTE_H
#define _NUVIX_NET_ROUTE_H

#include <nuvix/ctypes.h>
#include <nuvix/netdev.h>

struct routeresult {
    struct netdev *dev;
    __be32 hop;
    __be32 src;
};

int route_add(__be32 dst, __be32 mask, __be32 gateway, struct netdev *dev);
int route_del(__be32 dst, __be32 mask, __be32 gateway, struct netdev *dev);
int route_lookup(__be32 dst, struct routeresult *res);

#endif /* _NUVIX_NET_ROUTE_H */
