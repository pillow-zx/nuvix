#include <nuvix/bitops.h>
#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/spinlock.h>

#include "ipv4.h"
#include "route.h"

#define ROUTE_TABLE_SIZE 32U

struct routentry {
    __be32 dst;
    __be32 mask;
    __be32 gateway;
    struct netdev *dev;
    bool valid;
};

static struct {
    DECLARE_SPINLOCK(lock);
    struct routentry table[ROUTE_TABLE_SIZE];
} rttable = {.lock = SPINLOCK_INITIALIZER};

static bool route_mask_valid(__be32 mask)
{
    uint32_t inv = ~ntohl(mask);

    return (inv & (inv + 1U)) == 0;
}

int route_add(__be32 dst, __be32 mask, __be32 gateway, struct netdev *dev)
{
    struct routentry *slot = NULL;
    unsigned long flags;

    if (!dev || !route_mask_valid(mask))
        return -EINVAL;

    dst &= mask;

    spin_lock_irqsave(&rttable.lock, flags);
    for (unsigned int i = 0; i < ROUTE_TABLE_SIZE; ++i) {
        struct routentry *e = &rttable.table[i];

        if (!e->valid) {
            if (!slot)
                slot = e;
            continue;
        }
        if (e->dst == dst && e->mask == mask && e->gateway == gateway &&
            e->dev == dev) {
            spin_unlock_irqrestore(&rttable.lock, flags);
            return -EEXIST;
        }
    }

    if (!slot) {
        spin_unlock_irqrestore(&rttable.lock, flags);
        return -ENOSPC;
    }

    slot->dst = dst;
    slot->mask = mask;
    slot->gateway = gateway;
    slot->dev = dev;
    slot->valid = true;
    spin_unlock_irqrestore(&rttable.lock, flags);
    return 0;
}

int route_del(__be32 dst, __be32 mask, __be32 gateway, struct netdev *dev)
{
    unsigned long flags;

    if (!route_mask_valid(mask))
        return -EINVAL;

    dst &= mask;

    spin_lock_irqsave(&rttable.lock, flags);
    for (unsigned int i = 0; i < ROUTE_TABLE_SIZE; ++i) {
        struct routentry *e = &rttable.table[i];

        if (!e->valid)
            continue;
        if (e->dst == dst && e->mask == mask && e->gateway == gateway &&
            (!dev || e->dev == dev)) {
            e->valid = false;
            spin_unlock_irqrestore(&rttable.lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&rttable.lock, flags);
    return -ENOENT;
}

int route_lookup(__be32 dst, struct routeresult *res)
{
    struct netdev *local;
    struct routentry *best = NULL;
    int best_prefix = -1;
    __be32 dev_mask;
    unsigned long flags;

    if (!dst || !res)
        return -EINVAL;
    if (ipv4_is_zeronet(dst) || ipv4_is_multicast(dst))
        return -ENETUNREACH;

    if (ipv4_is_lbcast(dst)) {
        struct netdev *bdev = NULL;
        __be32 src = 0;

        spin_lock_irqsave(&rttable.lock, flags);
        for (unsigned int i = 0; i < ROUTE_TABLE_SIZE; ++i) {
            struct routentry *e = &rttable.table[i];
            unsigned int dflags;

            if (!e->valid || e->mask != 0)
                continue;
            dflags = READ_ONCE(e->dev->flags);
            if (!(dflags & IFF_UP) || (dflags & IFF_LOOPBACK))
                continue;
            bdev = e->dev;
            break;
        }
        spin_unlock_irqrestore(&rttable.lock, flags);

        if (bdev)
            src = ipv4dev_addr(bdev);
        if (!src) {
            bdev = ipv4dev_default(&src);
            if (!bdev)
                return -ENETUNREACH;
        }
        res->dev = bdev;
        res->hop = dst;
        res->src = src;
        res->type = RT_BROADCAST;
        return 0;
    }

    local = ipv4dev_find(dst);
    if (local || ipv4_is_loopback(dst)) {
        struct netdev *lo = netdev_find("lo");

        if (!lo || !(READ_ONCE(lo->flags) & IFF_UP))
            return -ENETUNREACH;
        res->dev = lo;
        res->hop = dst;
        res->src = local ? dst : ipv4dev_addr(lo);
        res->type = RT_LOCAL;
        if (!res->src)
            return -EADDRNOTAVAIL;
        return 0;
    }

    spin_lock_irqsave(&rttable.lock, flags);
    for (unsigned int i = 0; i < ROUTE_TABLE_SIZE; ++i) {
        struct routentry *e = &rttable.table[i];
        int prefix;

        if (!e->valid || !(READ_ONCE(e->dev->flags) & IFF_UP))
            continue;
        if ((dst & e->mask) != e->dst)
            continue;

        prefix = (int)hweight32(ntohl(e->mask));
        if (prefix > best_prefix) {
            best_prefix = prefix;
            best = e;
        }
    }

    if (!best) {
        spin_unlock_irqrestore(&rttable.lock, flags);
        return -ENETUNREACH;
    }

    res->dev = best->dev;
    res->hop = best->gateway ? best->gateway : dst;
    spin_unlock_irqrestore(&rttable.lock, flags);

    ipv4dev_get(res->dev, &res->src, &dev_mask);

    if (!res->src)
        return -EADDRNOTAVAIL;
    res->type = ipv4_is_subnet_bcast(dst, res->src, dev_mask) ? RT_BROADCAST
                                                              : RT_UNICAST;
    return 0;
}
