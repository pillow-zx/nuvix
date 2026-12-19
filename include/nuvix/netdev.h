#ifndef _NUVIX_NETDEV_H
#define _NUVIX_NETDEV_H

#include <nuvix/ctypes.h>
#include <nuvix/list.h>
#include <nuvix/netbuff.h>

#define IFNAMSIZ        16
#define IFF_UP          (1U << 0)
#define IFF_BROADCAST   (1U << 1)
#define IFF_LOOPBACK    (1U << 3)
#define IFF_RUNNING     (1U << 6)

#define ETH_ALEN        6
#define ETH_HLEN        14
#define ETH_MTU_DEFAULT 1500

struct ipv4dev;
struct netdev;

struct netdev_operations {
    int (*xmit)(struct netdev *dev, struct netbuff *nb);
};

struct netdev {
    char name[IFNAMSIZ];
    struct list_head node;
    unsigned int flags;
    uint8_t mac[ETH_ALEN];
    uint16_t mtu;
    struct ipv4dev *ip_ptr;
    const struct netdev_operations *ops;
};

int netdev_register(struct netdev *dev);
void netdev_unregister(struct netdev *dev);
struct netdev *netdev_find(const char *name);

void netdev_open(struct netdev *dev);
void netdev_stop(struct netdev *dev);
int netdev_xmit(struct netdev *dev, struct netbuff *nb);

void netdev_rx(struct netbuff *nb);

#endif /* _NUVIX_NETDEV_H */
