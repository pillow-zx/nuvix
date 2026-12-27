#include <nuvix/alloc.h>
#include <nuvix/atomic.h>
#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/spinlock.h>

#include "arp.h"
#include "eth.h"
#include "icmp.h"
#include "inet.h"
#include "ipv4.h"
#include "raw.h"
#include "route.h"
#include "tcp.h"
#include "udp.h"

struct ipv4dev {
    struct netdev *dev;
    struct list_head node;
    __be32 addr;
    __be32 netmask;
};

static struct {
    DECLARE_SPINLOCK(lock);
    struct list_head list;
} ipv4devs = {
    .lock = SPINLOCK_INITIALIZER,
    .list = LIST_INIT_HEAD(ipv4devs.list),
};

static atomic_t ipv4_nextid = ATOMIC_INIT(0);

void ipv4dev_get(const struct netdev *dev, __be32 *addr, __be32 *netmask)
{
    const struct ipv4dev *idev;
    unsigned long flags;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    idev = dev->ip_ptr;
    if (addr)
        *addr = idev ? idev->addr : 0;
    if (netmask)
        *netmask = idev ? idev->netmask : 0;
    spin_unlock_irqrestore(&ipv4devs.lock, flags);
}

__be32 ipv4dev_addr(const struct netdev *dev)
{
    __be32 addr;

    ipv4dev_get(dev, &addr, NULL);
    return addr;
}

__be32 ipv4dev_netmask(const struct netdev *dev)
{
    __be32 netmask;

    ipv4dev_get(dev, NULL, &netmask);
    return netmask;
}

static struct ipv4dev *ipv4dev_get_or_alloc(struct netdev *dev)
{
    struct ipv4dev *fresh;
    struct ipv4dev *idev;
    unsigned long flags;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    idev = dev->ip_ptr;
    spin_unlock_irqrestore(&ipv4devs.lock, flags);
    if (idev)
        return idev;

    fresh = kmalloc(sizeof(*fresh), ALLOC_WAIT | ALLOC_ZERO);
    if (!fresh)
        return NULL;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    if (!dev->ip_ptr) {
        fresh->dev = dev;
        INIT_LIST_HEAD(&fresh->node);
        list_add_tail(&fresh->node, &ipv4devs.list);
        dev->ip_ptr = fresh;
        fresh = NULL;
    }
    idev = dev->ip_ptr;
    spin_unlock_irqrestore(&ipv4devs.lock, flags);

    kfree(fresh);
    return idev;
}

int ipv4dev_set_addr(struct netdev *dev, __be32 addr)
{
    struct ipv4dev *idev = ipv4dev_get_or_alloc(dev);
    unsigned long flags;

    if (!idev)
        return -ENOMEM;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    idev->addr = addr;
    spin_unlock_irqrestore(&ipv4devs.lock, flags);
    return 0;
}

int ipv4dev_set_netmask(struct netdev *dev, __be32 netmask)
{
    struct ipv4dev *idev = ipv4dev_get_or_alloc(dev);
    unsigned long flags;

    if (!idev)
        return -ENOMEM;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    idev->netmask = netmask;
    spin_unlock_irqrestore(&ipv4devs.lock, flags);
    return 0;
}

static struct netdev *ipv4dev_find_locked(__be32 addr)
{
    struct ipv4dev *idev;

    if (!addr)
        return NULL;

    list_for_each_entry (idev, &ipv4devs.list, node) {
        unsigned int dflags = READ_ONCE(idev->dev->flags);

        if (!(dflags & IFF_UP))
            continue;
        if (idev->addr == addr ||
            ((dflags & IFF_LOOPBACK) && idev->addr && ipv4_is_loopback(addr)))
            return idev->dev;
    }
    return NULL;
}

struct netdev *ipv4dev_find(__be32 addr)
{
    struct netdev *dev;
    unsigned long flags;

    if (!addr)
        return NULL;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    dev = ipv4dev_find_locked(addr);
    spin_unlock_irqrestore(&ipv4devs.lock, flags);
    return dev;
}

struct netdev *ipv4dev_default(__be32 *addr)
{
    struct ipv4dev *idev;
    unsigned long flags;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    list_for_each_entry (idev, &ipv4devs.list, node) {
        unsigned int dflags = READ_ONCE(idev->dev->flags);

        if (!(dflags & IFF_UP) || (dflags & IFF_LOOPBACK))
            continue;
        if (!idev->addr)
            continue;
        if (addr)
            *addr = idev->addr;
        spin_unlock_irqrestore(&ipv4devs.lock, flags);
        return idev->dev;
    }
    spin_unlock_irqrestore(&ipv4devs.lock, flags);
    return NULL;
}

static int ipv4_can_deliver(struct netbuff *nb, __be32 src, __be32 dst)
{
    const struct netdev *dev = nb->dev;
    bool from_lo = (READ_ONCE(dev->flags) & IFF_LOOPBACK) != 0;
    const struct ipv4dev *idev;
    struct netdev *dst_dev;
    __be32 dev_ip;
    __be32 dev_mask;
    unsigned long flags;

    spin_lock_irqsave(&ipv4devs.lock, flags);
    idev = dev->ip_ptr;
    dev_ip = idev ? idev->addr : 0;
    dev_mask = idev ? idev->netmask : 0;
    if (!ipv4_valid(src, dev_ip, dev_mask, from_lo)) {
        spin_unlock_irqrestore(&ipv4devs.lock, flags);
        return -EINVAL;
    }

    if (ipv4_is_lbcast(dst) || ipv4_is_subnet_bcast(dst, dev_ip, dev_mask)) {
        spin_unlock_irqrestore(&ipv4devs.lock, flags);
        nb->pkt_type = NETBUFF_PKT_BROADCAST;
        return 0;
    }

    dst_dev = ipv4dev_find_locked(dst);
    spin_unlock_irqrestore(&ipv4devs.lock, flags);

    if (!dst_dev)
        return -EHOSTUNREACH;
    if (!from_lo &&
        (ipv4_is_loopback(dst) || (READ_ONCE(dst_dev->flags) & IFF_LOOPBACK)))
        return -EINVAL;
    return 0;
}

void ipv4_rcv(struct netbuff *nb)
{
    struct netbuff *nbuff __free(netbuff) = nb;
    const struct ipv4hdr *ip;
    size_t ihl;
    uint16_t tot_len;
    uint8_t proto;
    __be32 src;
    __be32 dst;
    bool raw;

    if (!nbuff->dev || netbuff_len(nbuff) < IPV4_HLEN_MIN)
        return;

    ip = (const struct ipv4hdr *)nbuff->data;
    if (ip->version != 4 || ip->ihl < 5)
        return;

    ihl = (size_t)ip->ihl * 4U;
    tot_len = ntohs(ip->tot_len);
    if (tot_len < ihl || tot_len > netbuff_len(nbuff))
        return;

    netbuff_trim(nbuff, tot_len);
    if (inet_cksum(ip, ihl) != 0)
        return;
    if (ntohs(ip->frag_off) & (IPV4_MF | IPV4_OFFMASK))
        return;

    src = ip->src;
    dst = ip->dst;
    proto = ip->protocol;
    if (ipv4_can_deliver(nbuff, src, dst) != 0)
        return;

    raw = raw_rcv(nbuff, src, dst, proto);
    netbuff_pull(nbuff, ihl);

    switch (proto) {
    case IPPROTO_ICMP:
        icmp_rcv(move(nbuff), src, dst);
        return;
    case IPPROTO_TCP:
        tcp_rcv(move(nbuff), src, dst);
        return;
    case IPPROTO_UDP:
        udp_rcv(move(nbuff), ip, tot_len);
        return;
    default:
        if (raw)
            return;
        icmp_unreach(nbuff, ip, tot_len, ICMP_PROT_UNREACH);
    }
}

int ipv4_xmit(struct netbuff *nb, const struct routeresult *rt, __be32 src,
              __be32 dst, uint8_t proto)
{
    struct ipv4hdr *ip;
    size_t tot_len;
    __be32 saddr = src ? src : rt->src;

    if (!saddr || (ipv4_is_loopback(saddr) &&
                   !(READ_ONCE(rt->dev->flags) & IFF_LOOPBACK))) {
        netbuff_free(nb);
        return -EINVAL;
    }

    tot_len = IPV4_HLEN_MIN + netbuff_len(nb);
    if (tot_len > READ_ONCE(rt->dev->mtu) || tot_len > 0xffffU) {
        netbuff_free(nb);
        return -EMSGSIZE;
    }

    ip = netbuff_push(nb, IPV4_HLEN_MIN);
    if (!ip) {
        netbuff_free(nb);
        return -ENOMEM;
    }

    ip->version = 4;
    ip->ihl = IPV4_HLEN_MIN / 4U;
    ip->tos = 0;
    ip->tot_len = htons((uint16_t)tot_len);
    ip->id = htons((uint16_t)atomic_add_return_relaxed(1, &ipv4_nextid));
    ip->frag_off = htons(IPV4_DF);
    ip->ttl = IPV4_TTL_DEFAULT;
    ip->protocol = proto;
    ip->csum = 0;
    ip->src = saddr;
    ip->dst = dst;
    ip->csum = inet_cksum(ip, IPV4_HLEN_MIN);

    if (rt->type == RT_BROADCAST)
        return eth_xmit(rt->dev, nb, eth_broadcast, ETH_P_IP);
    return arp_xmit(rt->dev, rt->hop, nb);
}
