#include <nuvix/alloc.h>
#include <nuvix/byteorder.h>
#include <nuvix/errno.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/time.h>
#include <nuvix/workqueue.h>

#include "arp.h"
#include "eth.h"
#include "ipv4.h"

#define ARP_TABLE_SIZE  32U
#define ARP_PENDING_MAX 4U
#define ARP_RESOLVED_MS (300U * 1000U)
#define ARP_PENDING_MS  3000U
#define ARP_RETRY_MS    1000U

enum arp_state {
    ARP_FREE = 0,
    ARP_PENDING,
    ARP_RESOLVED,
};

struct arpentry {
    struct netdev *dev;
    __be32 ip;
    uint8_t mac[ETH_ALEN];
    enum arp_state state;
    uint64_t timeout;
    uint64_t timestart;
    struct list_head pending;
    unsigned int count;
};

static struct {
    DECLARE_SPINLOCK(lock);
    struct arpentry table[ARP_TABLE_SIZE];
} arptable = {.lock = SPINLOCK_INITIALIZER};

static void arp_work_fn(struct work *work);
static DEFINE_WORK_TIMEOUT(arp_work, arp_work_fn);

static bool eth_mac_valid(const uint8_t mac[ETH_ALEN])
{
    if (mac[0] & 1U)
        return false;
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
}

static void arp_drop_list(struct list_head *list)
{
    struct netbuff *nb;
    struct netbuff *tmp;

    list_for_each_entry_safe (nb, tmp, list, node) {
        list_del_init(&nb->node);
        netbuff_free(nb);
    }
}

static void arp_flush_list(struct list_head *list, const uint8_t mac[ETH_ALEN])
{
    struct netbuff *nb;
    struct netbuff *tmp;

    list_for_each_entry_safe (nb, tmp, list, node) {
        list_del_init(&nb->node);
        eth_xmit(nb->dev, nb, mac, ETH_P_IP);
    }
}

static void arp_expire_entry(struct arpentry *e, uint64_t now,
                             struct list_head *dropped)
{
    if (e->state == ARP_FREE || now < e->timeout)
        return;

    if (e->state == ARP_PENDING) {
        list_splice_init(&e->pending, dropped);
        e->count = 0;
    }
    e->state = ARP_FREE;
    e->dev = NULL;
    e->ip = 0;
}

static struct arpentry *arp_lookup_locked(const struct netdev *dev, __be32 ip,
                                          uint64_t now,
                                          struct list_head *dropped)
{
    for (unsigned int i = 0; i < ARP_TABLE_SIZE; ++i) {
        arp_expire_entry(&arptable.table[i], now, dropped);
        if (arptable.table[i].state != ARP_FREE &&
            arptable.table[i].dev == dev && arptable.table[i].ip == ip)
            return &arptable.table[i];
    }
    return NULL;
}

static struct arpentry *arp_alloc_locked(struct list_head *dropped)
{
    struct arpentry *resolved = NULL;
    struct arpentry *pending = NULL;
    struct arpentry *victim;

    for (unsigned int i = 0; i < ARP_TABLE_SIZE; ++i) {
        struct arpentry *e = &arptable.table[i];

        if (e->state == ARP_FREE) {
            INIT_LIST_HEAD(&e->pending);
            e->count = 0;
            return e;
        }
        if (e->state == ARP_RESOLVED) {
            if (!resolved || e->timeout < resolved->timeout)
                resolved = e;
        } else {
            if (!pending || e->timeout < pending->timeout)
                pending = e;
        }
    }

    victim = resolved ? resolved : pending;
    if (victim->state == ARP_PENDING) {
        list_splice_init(&victim->pending, dropped);
        victim->count = 0;
    } else {
        INIT_LIST_HEAD(&victim->pending);
    }
    victim->state = ARP_FREE;
    victim->dev = NULL;
    victim->ip = 0;
    return victim;
}

static int arp_send(struct netdev *dev, uint16_t oper,
                    const uint8_t dst[ETH_ALEN], const uint8_t tha[ETH_ALEN],
                    __be32 tpa)
{
    struct netbuff *nb;
    struct arphdr *arp;

    nb = netbuff_alloc(NET_IP_ALIGN + ETH_HLEN + sizeof(*arp), ALLOC_NOWAIT);
    if (!nb)
        return -ENOMEM;

    netbuff_reserve(nb, NET_IP_ALIGN + ETH_HLEN);
    arp = netbuff_put(nb, sizeof(*arp));

    arp->htype = htons(ARP_HRD_ETHER);
    arp->ptype = htons(ETH_P_IP);
    arp->hlen = ETH_ALEN;
    arp->plen = sizeof(__be32);
    arp->oper = htons(oper);
    memcpy(arp->sha, dev->mac, ETH_ALEN);
    arp->spa = ipv4dev_addr(dev);
    memcpy(arp->tha, tha, ETH_ALEN);
    arp->tpa = tpa;
    return eth_xmit(dev, nb, dst, ETH_P_ARP);
}

static void arp_update(struct netdev *dev, __be32 ip,
                       const uint8_t mac[ETH_ALEN], bool create)
{
    LIST_HEAD(tx_list);
    LIST_HEAD(dropped);
    struct arpentry *e;
    uint64_t now;
    unsigned long flags;

    spin_lock_irqsave(&arptable.lock, flags);
    now = time_read();
    e = arp_lookup_locked(dev, ip, now, &dropped);
    if (!e) {
        if (!create) {
            spin_unlock_irqrestore(&arptable.lock, flags);
            arp_drop_list(&dropped);
            return;
        }
        e = arp_alloc_locked(&dropped);
    }

    if (e->state == ARP_PENDING) {
        list_splice_init(&e->pending, &tx_list);
        e->count = 0;
    }
    e->dev = dev;
    e->ip = ip;
    memcpy(e->mac, mac, ETH_ALEN);
    e->state = ARP_RESOLVED;
    e->timeout = now + time_ticks_from_ms(ARP_RESOLVED_MS);
    spin_unlock_irqrestore(&arptable.lock, flags);

    arp_drop_list(&dropped);
    arp_flush_list(&tx_list, mac);
}

void arp_rcv(struct netbuff *nb)
{
    struct netdev *dev = nb->dev;
    struct arphdr *arp;
    uint16_t oper;
    uint8_t sender_mac[ETH_ALEN];
    __be32 sender_ip;
    __be32 target_ip;
    __be32 dev_ip;
    __be32 dev_mask;
    bool for_us;

    if (!dev || netbuff_len(nb) < sizeof(*arp))
        goto out;

    arp = netbuff_pull(nb, sizeof(*arp));
    if (ntohs(arp->htype) != ARP_HRD_ETHER || ntohs(arp->ptype) != ETH_P_IP)
        goto out;
    if (arp->hlen != ETH_ALEN || arp->plen != sizeof(__be32))
        goto out;

    oper = ntohs(arp->oper);
    if (oper != ARP_OP_REQ && oper != ARP_OP_REPLY)
        goto out;
    memcpy(sender_mac, arp->sha, ETH_ALEN);
    sender_ip = arp->spa;
    target_ip = arp->tpa;

    if (!eth_mac_valid(sender_mac) ||
        memcmp(sender_mac, dev->mac, ETH_ALEN) == 0)
        goto out;

    ipv4dev_get(dev, &dev_ip, &dev_mask);
    if (!ipv4_valid(sender_ip, dev_ip, dev_mask, false))
        goto out;

    for_us = dev_ip && target_ip == dev_ip;
    arp_update(dev, sender_ip, sender_mac, oper == ARP_OP_REQ && for_us);

    if (oper == ARP_OP_REQ && for_us)
        arp_send(dev, ARP_OP_REPLY, sender_mac, sender_mac, sender_ip);

out:
    netbuff_free(nb);
}

int arp_xmit(struct netdev *dev, __be32 hop, struct netbuff *nb)
{
    static const uint8_t zero_mac[ETH_ALEN] = {0};

    LIST_HEAD(dropped);
    uint8_t mac[ETH_ALEN];
    struct arpentry *e;
    uint64_t now;
    uint64_t retry;
    unsigned long flags;

    unsigned int dflags = READ_ONCE(dev->flags);

    if (!(dflags & IFF_UP)) {
        netbuff_free(nb);
        return -ENETDOWN;
    }
    if (dflags & IFF_LOOPBACK)
        return eth_xmit(dev, nb, zero_mac, ETH_P_IP);

    retry = time_ticks_from_ms(ARP_RETRY_MS);

    spin_lock_irqsave(&arptable.lock, flags);
    now = time_read();
    e = arp_lookup_locked(dev, hop, now, &dropped);
    if (e && e->state == ARP_RESOLVED) {
        memcpy(mac, e->mac, ETH_ALEN);
        spin_unlock_irqrestore(&arptable.lock, flags);
        arp_drop_list(&dropped);
        return eth_xmit(dev, nb, mac, ETH_P_IP);
    }

    if (!e) {
        e = arp_alloc_locked(&dropped);
        e->dev = dev;
        e->ip = hop;
        e->state = ARP_PENDING;
        e->timeout = now + time_ticks_from_ms(ARP_PENDING_MS);
        e->timestart = 0;
    }

    if (e->count >= ARP_PENDING_MAX) {
        struct netbuff *old =
            list_first_entry(&e->pending, struct netbuff, node);

        list_move_tail(&old->node, &dropped);
        e->count--;
    }
    nb->dev = dev;
    list_add_tail(&nb->node, &e->pending);
    e->count++;

    {
        bool send_req = !e->timestart || now - e->timestart >= retry;

        if (send_req)
            e->timestart = now;
        spin_unlock_irqrestore(&arptable.lock, flags);
        arp_drop_list(&dropped);
        if (send_req)
            arp_send(dev, ARP_OP_REQ, eth_broadcast, zero_mac, hop);
        workqueue_enqueue_timeout(syswq, &arp_work, retry);
    }
    return 0;
}

static void arp_work_fn(struct work *work)
{
    static const uint8_t zero_mac[ETH_ALEN] = {0};

    struct {
        struct netdev *dev;
        __be32 ip;
    } retries[ARP_TABLE_SIZE];
    LIST_HEAD(dropped);
    unsigned int nretries = 0;
    uint64_t retry = time_ticks_from_ms(ARP_RETRY_MS);
    uint64_t now;
    unsigned long flags;
    bool pending = false;

    (void)work;
    spin_lock_irqsave(&arptable.lock, flags);
    now = time_read();
    for (unsigned int i = 0; i < ARP_TABLE_SIZE; ++i) {
        struct arpentry *e = &arptable.table[i];

        arp_expire_entry(e, now, &dropped);
        if (e->state != ARP_PENDING)
            continue;
        pending = true;
        if (e->dev && (READ_ONCE(e->dev->flags) & IFF_UP) &&
            (!e->timestart || now - e->timestart >= retry)) {
            retries[nretries].dev = e->dev;
            retries[nretries].ip = e->ip;
            nretries++;
            e->timestart = now;
        }
    }
    spin_unlock_irqrestore(&arptable.lock, flags);

    arp_drop_list(&dropped);
    for (unsigned int i = 0; i < nretries; ++i)
        arp_send(retries[i].dev, ARP_OP_REQ, eth_broadcast, zero_mac,
                 retries[i].ip);

    if (pending)
        workqueue_enqueue_timeout(syswq, &arp_work, retry);
}
