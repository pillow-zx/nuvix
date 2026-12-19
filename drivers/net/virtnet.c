#define pr_fmt(fmt) "virtnet: " fmt

#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/bitops.h>
#include <nuvix/cleanup.h>
#include <nuvix/dma.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/list.h>
#include <nuvix/module.h>
#include <nuvix/netdev.h>
#include <nuvix/printk.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/virtio.h>
#include <nuvix/virtqueue.h>

#define VIRTIO_NET_F_MAC   (1ULL << 5)

#define VIRTNET_SLOT_SIZE  2048U
#define VIRTNET_RX_SLOTS   32U
#define VIRTNET_TX_SLOTS   32U
#define VIRTNET_DMA_ORDER  4U
#define VIRTNET_QUEUE_SIZE 64U

struct virtnet_hdr {
    __u8 flags;
    __u8 gso_type;
    __le16 hdr_len;
    __le16 gso_size;
    __le16 csum_start;
    __le16 csum_offset;
    __le16 num_buffers;
};

static_assert(sizeof(struct virtnet_hdr) == 12,
              "invalid virtio_net_hdr layout");

struct virtnet_wire {
    struct virtqueue *netvq;
    spinlock_t lock;
    uint8_t *bufs;
    dma_t dma;
};

struct virtnet {
    struct netdev ndev;
    struct virtio_dev *vdev;
    struct virtnet_wire rx;
    struct virtnet_wire tx;
    uint32_t txmask;
};

static inline struct virtnet *to_virtnet(struct netdev *dev)
{
    return container_of(dev, struct virtnet, ndev);
}

static void virtnet_wire_init(struct virtnet_wire *wire, struct virtqueue *vq,
                              uint8_t *bufs, dma_t dma)
{
    wire->netvq = vq;
    spin_lock_init(&wire->lock);
    wire->bufs = bufs;
    wire->dma = dma;
}

static int virtnet_transmit_rx(struct virtnet *vnet, unsigned int idx)
{
    struct vq_sg sg = {
        .addr = vnet->rx.dma + (dma_t)idx * VIRTNET_SLOT_SIZE,
        .len = VIRTNET_SLOT_SIZE,
    };

    return vq_add(vnet->rx.netvq, &sg, 0, 1, (void *)(uintptr_t)(idx + 1));
}

static struct netbuff *virtnet_copy_rx(struct virtnet *vnet, unsigned int idx,
                                       uint32_t len)
{
    struct netbuff *nb;
    size_t framesz;
    uint8_t *frame;
    void *dst;

    if (len <= sizeof(struct virtnet_hdr) || len > VIRTNET_SLOT_SIZE)
        return NULL;

    framesz = (size_t)len - sizeof(struct virtnet_hdr);
    frame = vnet->rx.bufs + (size_t)idx * VIRTNET_SLOT_SIZE +
            sizeof(struct virtnet_hdr);

    nb = netbuff_alloc(framesz, ALLOC_NOWAIT);
    if (!nb)
        return NULL;

    dst = netbuff_put(nb, framesz);

    memcpy(dst, frame, framesz);
    nb->dev = &vnet->ndev;
    return nb;
}

static void virtnet_rx_done(struct virtqueue *vq)
{
    struct virtnet *vnet = vq->dev->dev.priv;
    LIST_HEAD(received);
    struct netbuff *nb;
    struct netbuff *tmp;
    unsigned long flags;
    bool reposted = false;
    void *cookie;
    uint32_t len;

    spin_lock_irqsave(&vnet->rx.lock, flags);
    while ((cookie = vq_get_buf(vq, &len)) != NULL) {
        unsigned int idx = (unsigned int)((uintptr_t)cookie - 1);

        if (WARN(idx >= VIRTNET_RX_SLOTS, "invalid rx slot index %u\n", idx))
            continue;

        dma_rmb();
        nb = virtnet_copy_rx(vnet, idx, len);
        if (nb)
            list_add_tail(&nb->node, &received);

        if (!WARN(virtnet_transmit_rx(vnet, idx) != 0,
                  "failed to repost rx slot %u\n", idx))
            reposted = true;
    }
    if (reposted)
        vq_kick(vq);
    spin_unlock_irqrestore(&vnet->rx.lock, flags);

    list_for_each_entry_safe (nb, tmp, &received, node) {
        list_del_init(&nb->node);
        netdev_rx(nb);
    }
}

static void virtnet_reclaim_tx(struct virtnet *vnet)
{
    void *cookie;
    uint32_t len;

    while ((cookie = vq_get_buf(vnet->tx.netvq, &len)) != NULL) {
        unsigned int idx = (unsigned int)((uintptr_t)cookie - 1);

        if (WARN(idx >= VIRTNET_TX_SLOTS, "invalid tx slot index %u\n", idx))
            continue;
        BIT_CLEAR(vnet->txmask, idx);
    }
}

static void virtnet_tx_done(struct virtqueue *vq)
{
    struct virtnet *vnet = vq->dev->dev.priv;
    unsigned long flags;

    spin_lock_irqsave(&vnet->tx.lock, flags);
    virtnet_reclaim_tx(vnet);
    spin_unlock_irqrestore(&vnet->tx.lock, flags);
}

static int virtnet_xmit(struct netdev *dev, struct netbuff *nb)
{
    struct virtnet *vnet = to_virtnet(dev);
    size_t framesz = netbuff_len(nb);
    size_t framemax = VIRTNET_SLOT_SIZE - sizeof(struct virtnet_hdr);
    struct vq_sg sg;
    unsigned long flags;
    uint32_t mask;
    unsigned int slot;
    uint8_t *buf;
    int ret;

    if (WARN(framesz == 0 || framesz > framemax,
             "invalid tx frame length %zu\n", framesz)) {
        ret = -EMSGSIZE;
        goto free;
    }

    spin_lock_irqsave(&vnet->tx.lock, flags);
    virtnet_reclaim_tx(vnet);
    mask = ~vnet->txmask;
    if (!mask) {
        ret = -EBUSY;
        goto unlock;
    }

    slot = ffs(mask) - 1;
    BIT_SET(vnet->txmask, slot);

    buf = vnet->tx.bufs + (size_t)slot * VIRTNET_SLOT_SIZE;
    memset(buf, 0, sizeof(struct virtnet_hdr));
    memcpy(buf + sizeof(struct virtnet_hdr), nb->data, framesz);
    dma_wmb();

    sg.addr = vnet->tx.dma + (dma_t)slot * VIRTNET_SLOT_SIZE;
    sg.len = (uint32_t)(sizeof(struct virtnet_hdr) + framesz);
    ret = vq_add(vnet->tx.netvq, &sg, 1, 0, (void *)(uintptr_t)(slot + 1));
    if (ret)
        BIT_CLEAR(vnet->txmask, slot);
    else
        vq_kick(vnet->tx.netvq);

unlock:
    spin_unlock_irqrestore(&vnet->tx.lock, flags);
free:
    netbuff_free(nb);
    return ret;
}

static const struct netdev_operations virtnet_ops = {
    .xmit = virtnet_xmit,
};

static int virtnet_read_mac(struct virtio_dev *dev, uint8_t mac[ETH_ALEN])
{
    if (!(dev->features & VIRTIO_NET_F_MAC))
        return 0;

    for (unsigned int i = 0; i < ETH_ALEN; ++i) {
        int ret = virtio_config_read8(dev, i, &mac[i]);

        if (ret)
            return ret;
    }
    return 0;
}

static int virtnet_prime_rx(struct virtnet *vnet)
{
    unsigned long flags;
    int ret = 0;

    spin_lock_irqsave(&vnet->rx.lock, flags);
    for (unsigned int i = 0; i < VIRTNET_RX_SLOTS; ++i) {
        ret = virtnet_transmit_rx(vnet, i);
        if (ret)
            break;
    }
    if (!ret)
        vq_kick(vnet->rx.netvq);
    spin_unlock_irqrestore(&vnet->rx.lock, flags);
    return ret;
}

static int virtnet_probe(struct device *device)
{
    static unsigned int eth_index;

    struct virtio_dev *dev = to_virtio_device(device);
    struct virtnet *vnet __free(kfree) = NULL;
    uint8_t *rx_bufs __free(dma_coherent) = NULL;
    uint8_t *tx_bufs __free(dma_coherent) = NULL;
    dma_t rx_dma = 0;
    dma_t tx_dma = 0;
    int ret;

    vnet = kmalloc(sizeof(*vnet), ALLOC_NOWAIT | ALLOC_ZERO);
    if (!vnet)
        return -ENOMEM;

    ret = virtnet_read_mac(dev, vnet->ndev.mac);
    if (ret)
        return ret;

    rx_bufs = dma_alloc_coherent(VIRTNET_DMA_ORDER, &rx_dma);
    if (!rx_bufs)
        return -ENOMEM;
    tx_bufs = dma_alloc_coherent(VIRTNET_DMA_ORDER, &tx_dma);
    if (!tx_bufs)
        return -ENOMEM;

    ret = vq_create(dev, VIRTNET_QUEUE_SIZE, virtnet_rx_done);
    if (ret)
        return ret;
    ret = vq_create(dev, VIRTNET_QUEUE_SIZE, virtnet_tx_done);
    if (ret)
        return ret;

    vnet->vdev = dev;
    virtnet_wire_init(&vnet->rx, dev->vqs[0], rx_bufs, rx_dma);
    virtnet_wire_init(&vnet->tx, dev->vqs[1], tx_bufs, tx_dma);

    snprintf(vnet->ndev.name, sizeof(vnet->ndev.name), "eth%u", eth_index);
    vnet->ndev.flags = IFF_BROADCAST;
    vnet->ndev.mtu = ETH_MTU_DEFAULT;
    vnet->ndev.ops = &virtnet_ops;

    device->priv = vnet;
    ret = netdev_register(&vnet->ndev);
    if (ret)
        goto err;

    ret = virtio_dev_ready(dev);
    if (ret) {
        netdev_unregister(&vnet->ndev);
        goto err;
    }

    ret = virtnet_prime_rx(vnet);
    if (ret)
        pr_warn("failed to prime %s rx queue (%d)\n", vnet->ndev.name, ret);

    eth_index++;
    pr_info("registered %s mac=%02x:%02x:%02x:%02x:%02x:%02x mtu=%u\n",
            vnet->ndev.name, vnet->ndev.mac[0], vnet->ndev.mac[1],
            vnet->ndev.mac[2], vnet->ndev.mac[3], vnet->ndev.mac[4],
            vnet->ndev.mac[5], vnet->ndev.mtu);

    keep(rx_bufs);
    keep(tx_bufs);
    keep(vnet);
    return 0;

err:
    device->priv = NULL;
    return ret;
}

static struct virtio_driver virtnet_driver = {
    .drv =
        {
            .name = "virtio-net",
            .bus = &virtio_bus,
            .probe = virtnet_probe,
        },
    .device_id = VIRTIO_ID_NET,
    .features = VIRTIO_NET_F_MAC,
};

MODULE_DRIVER_INIT(virtnet, 81);
