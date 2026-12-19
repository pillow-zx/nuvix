#define pr_fmt(fmt) "net: " fmt

#include "eth.h"
#include "ipv4.h"

#include <nuvix/assert.h>
#include <nuvix/cleanup.h>
#include <nuvix/errno.h>
#include <nuvix/module.h>
#include <nuvix/netdev.h>
#include <nuvix/printk.h>
#include <nuvix/sched.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/task.h>
#include <nuvix/wait.h>

#define NET_RX_QUEUE_MAX 256U

static DEFINE_SPINLOCK(netdevs_lock);
static LIST_HEAD(netdevs);

static struct netdev_rxstation {
    struct wait_queue wq;
    struct list_head queue;
    unsigned int count;
} netdev_rxstation = {
    .wq = WAIT_QUEUE_INITIALIZER(netdev_rxstation.wq),
    .queue = LIST_INIT_HEAD(netdev_rxstation.queue),
};

static struct netdev *netdev_find_locked(const char *name)
{
    struct netdev *entry;

    list_for_each_entry (entry, &netdevs, node) {
        if (strcmp(entry->name, name) == 0)
            return entry;
    }
    return NULL;
}

int netdev_register(struct netdev *dev)
{
    unsigned long flags;

    if (WARN(!dev || dev->name[0] == '\0', "invalid netdev name\n"))
        return -EINVAL;
    if (WARN(!dev->ops || !dev->ops->xmit, "netdev requires xmit op\n"))
        return -EINVAL;

    spin_lock_irqsave(&netdevs_lock, flags);
    if (WARN(netdev_find_locked(dev->name) != NULL,
             "duplicate netdev name: %s\n", dev->name)) {
        spin_unlock_irqrestore(&netdevs_lock, flags);
        return -EEXIST;
    }
    dev->ip_ptr = NULL;
    INIT_LIST_HEAD(&dev->node);
    list_add_tail(&dev->node, &netdevs);
    spin_unlock_irqrestore(&netdevs_lock, flags);
    return 0;
}

void netdev_unregister(struct netdev *dev)
{
    unsigned long flags;

    spin_lock_irqsave(&netdevs_lock, flags);
    list_del_init(&dev->node);
    spin_unlock_irqrestore(&netdevs_lock, flags);

    ipv4dev_detach(dev);
}

struct netdev *netdev_find(const char *name)
{
    struct netdev *dev;
    unsigned long flags;

    spin_lock_irqsave(&netdevs_lock, flags);
    dev = netdev_find_locked(name);
    spin_unlock_irqrestore(&netdevs_lock, flags);
    return dev;
}

void netdev_open(struct netdev *dev)
{
    unsigned long flags;

    spin_lock_irqsave(&netdevs_lock, flags);
    WRITE_ONCE(dev->flags, dev->flags | IFF_UP | IFF_RUNNING);
    spin_unlock_irqrestore(&netdevs_lock, flags);
}

void netdev_stop(struct netdev *dev)
{
    unsigned long flags;

    spin_lock_irqsave(&netdevs_lock, flags);
    WRITE_ONCE(dev->flags, dev->flags & ~(IFF_UP | IFF_RUNNING));
    spin_unlock_irqrestore(&netdevs_lock, flags);
}

int netdev_xmit(struct netdev *dev, struct netbuff *nb)
{
    if (!(READ_ONCE(dev->flags) & IFF_UP)) {
        netbuff_free(nb);
        return -ENETDOWN;
    }
    nb->dev = dev;
    return dev->ops->xmit(dev, nb);
}

void netdev_rx(struct netbuff *nb)
{
    unsigned long flags;

    spin_lock_irqsave(&netdev_rxstation.wq.lock, flags);
    if (netdev_rxstation.count >= NET_RX_QUEUE_MAX) {
        spin_unlock_irqrestore(&netdev_rxstation.wq.lock, flags);
        netbuff_free(nb);
        return;
    }
    list_add_tail(&nb->node, &netdev_rxstation.queue);
    netdev_rxstation.count++;
    wake_up_one_locked(&netdev_rxstation.wq);
    spin_unlock_irqrestore(&netdev_rxstation.wq.lock, flags);
}

static int netdev_ktask(void *arg)
{
    (void)arg;

    for (;;) {
        LIST_HEAD(batch);
        struct netbuff *nb;
        struct netbuff *tmp;
        unsigned long flags;

        wait_event(&netdev_rxstation.wq, !list_empty(&netdev_rxstation.queue));

        spin_lock_irqsave(&netdev_rxstation.wq.lock, flags);
        list_splice_init(&netdev_rxstation.queue, &batch);
        netdev_rxstation.count = 0;
        spin_unlock_irqrestore(&netdev_rxstation.wq.lock, flags);

        list_for_each_entry_safe (nb, tmp, &batch, node) {
            list_del_init(&nb->node);
            eth_rcv(nb);
        }
    }
    return 0;
}

static int net_init(void)
{
    struct task *netd __free(task_put) = NULL;

    netd = ktask_alloc(netdev_ktask, NULL);
    if (!netd)
        return -ENOMEM;
    sched_publish(netd);
    return 0;
}

MODULE_INIT(net_init, 950);
