#define pr_fmt(fmt) "virtblk: " fmt

#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/blkdev.h>
#include <nuvix/completion.h>
#include <nuvix/dma.h>
#include <nuvix/errno.h>
#include <nuvix/macro.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/printk.h>
#include <nuvix/time.h>
#include <nuvix/virtio.h>
#include <nuvix/virtqueue.h>
#include <nuvix/wait.h>

#define VIRTIO_BLK_F_SIZE_MAX       (1ULL << 1)
#define VIRTIO_BLK_F_SEG_MAX        (1ULL << 2)
#define VIRTIO_BLK_F_RO             (1ULL << 5)
#define VIRTIO_BLK_F_FLUSH          (1ULL << 9)

#define VIRTIO_BLK_CAPACITY         0
#define VIRTIO_BLK_SIZE_MAX         8
#define VIRTIO_BLK_SEG_MAX          12

#define VIRTIO_BLK_T_IN             0
#define VIRTIO_BLK_T_OUT            1
#define VIRTIO_BLK_T_FLUSH          4
#define VIRTIO_BLK_S_OK             0
#define VIRTIO_BLK_S_IOERR          1
#define VIRTIO_BLK_S_UNSUPP         2

#define VIRTIO_BLK_QUEUE_SIZE       64U
#define VIRTIO_BLK_SLOTS            16U
#define VIRTIO_BLK_MAX_SEGS         32U
#define VIRTIO_BLK_BATCH_MAX        64U
#define VIRTIO_BLK_TIMEOUT_NS       (30ULL * NSEC_PER_SEC)

#define VIRTIO_BLK_SECTORS_PER_PAGE (PAGE_SIZE / BLK_SECTOR_SIZE)

struct virtblk_hdr {
    uint32_t type;
    uint8_t reserved[4];
    uint64_t sector;
};

struct virtblk_wire {
    struct virtblk_hdr header;
    uint8_t status;
};

struct virtblk_req {
    struct completion completion;
    struct virtblk_wire *wire;
    dma_t dma;
    uint32_t expected;
    uint16_t nr_descs;
    int result;
    bool busy;
};

struct virtblk_span {
    struct virtblk_req *req;
    unsigned int start;
    unsigned int count;
};

struct virtio_blk {
    struct blkdev bdev;
    struct virtqueue *vq;
    struct wait_queue available;
    unsigned int free_descs;
    uint32_t size_max;
    uint32_t seg_max;
    struct virtblk_req requests[VIRTIO_BLK_SLOTS];
};

struct virtblk_batch {
    struct virtio_blk *blk;
    struct blkio *ios;
    enum dma_direction direction;
    uint32_t type;
    unsigned int limit;
    unsigned int nr_spans;
    uint64_t deadline;
    dma_t dmas[VIRTIO_BLK_BATCH_MAX];
    struct vq_sg sgs[VIRTIO_BLK_MAX_SEGS + 2];
    struct virtblk_span spans[VIRTIO_BLK_SLOTS];
};

static struct virtblk_req *virtblk_try_reserve_locked(struct virtio_blk *blk,
                                                      unsigned int nr_descs)
{
    if (blk->free_descs < nr_descs)
        return NULL;
    for (unsigned int i = 0; i < VIRTIO_BLK_SLOTS; ++i) {
        struct virtblk_req *req = &blk->requests[i];

        if (req->busy)
            continue;
        req->busy = true;
        req->nr_descs = (uint16_t)nr_descs;
        blk->free_descs -= nr_descs;
        return req;
    }
    return NULL;
}

static struct virtblk_req *virtblk_try_reserve(struct virtio_blk *blk,
                                               unsigned int nr_descs)
{
    struct virtblk_req *req;
    unsigned long flags;

    spin_lock_irqsave(&blk->available.lock, flags);
    req = virtblk_try_reserve_locked(blk, nr_descs);
    spin_unlock_irqrestore(&blk->available.lock, flags);
    return req;
}

static struct virtblk_req *virtblk_reserve(struct virtio_blk *blk,
                                           unsigned int nr_descs)
{
    struct virtblk_req *req = NULL;

    wait_event(&blk->available,
               (req = virtblk_try_reserve_locked(blk, nr_descs)));
    return req;
}

static void virtblk_release(struct virtio_blk *blk, struct virtblk_req *req)
{
    unsigned long flags;

    spin_lock_irqsave(&blk->available.lock, flags);
    blk->free_descs += req->nr_descs;
    req->nr_descs = 0;
    req->busy = false;
    spin_unlock_irqrestore(&blk->available.lock, flags);
    wake_up_all(&blk->available);
}

static void virtblk_enqueue(struct virtblk_batch *b, struct virtblk_req *req,
                            uint64_t sector, unsigned int nr_segs,
                            unsigned int nr_pages)
{
    size_t total_len = (size_t)nr_pages * PAGE_SIZE;
    unsigned int num_out = 1;
    unsigned int num_in = 1;
    int ret;

    if (nr_segs) {
        if (b->type == VIRTIO_BLK_T_IN)
            num_in += nr_segs;
        else
            num_out += nr_segs;
    }
    req->wire->header = (struct virtblk_hdr){
        .type = b->type,
        .sector = sector,
    };
    req->wire->status = UINT8_MAX;
    req->expected = b->type == VIRTIO_BLK_T_IN ? (uint32_t)total_len + 1 : 1;
    b->sgs[0] = (struct vq_sg){req->dma, sizeof(req->wire->header)};
    b->sgs[nr_segs + 1] =
        (struct vq_sg){req->dma + offsetof(struct virtblk_wire, status), 1};

    ret = vq_add(b->blk->vq, b->sgs, num_out, num_in, req);
    Assert(!ret, "request slot lacked virtqueue capacity (%d)\n", ret);
}

static unsigned int virtblk_build_sgs(struct virtblk_batch *b,
                                      unsigned int start, unsigned int *nr_segs)
{
    uint64_t next;
    unsigned int count = 0;
    unsigned int segs = 0;

    while (start + count < b->limit) {
        unsigned int idx = start + count;
        int err;

        if (count && b->ios[idx].sector != next)
            break;
        err = dma_map_page(b->ios[idx].page, 0, PAGE_SIZE, b->direction,
                           &b->dmas[idx]);
        if (err) {
            if (!count)
                b->ios[idx].error = err;
            break;
        }
        b->ios[idx].error = 0;
        if (segs && b->dmas[idx] == b->sgs[segs].addr + b->sgs[segs].len &&
            b->sgs[segs].len <= b->blk->size_max - PAGE_SIZE) {
            b->sgs[segs].len += PAGE_SIZE;
        } else {
            if (segs == b->blk->seg_max) {
                dma_unmap_page(b->dmas[idx], PAGE_SIZE, b->direction);
                break;
            }
            b->sgs[++segs] = (struct vq_sg){b->dmas[idx], PAGE_SIZE};
        }
        next = b->ios[idx].sector + VIRTIO_BLK_SECTORS_PER_PAGE;
        ++count;
    }
    *nr_segs = segs;
    return count;
}

static void virtblk_unmap_pages(const struct virtblk_batch *b,
                                unsigned int start, unsigned int count)
{
    for (unsigned int i = 0; i < count; ++i)
        dma_unmap_page(b->dmas[start + i], PAGE_SIZE, b->direction);
}

static void virtblk_wait_spans(struct virtblk_batch *b)
{
    for (unsigned int i = 0; i < b->nr_spans; ++i) {
        struct virtblk_span *span = &b->spans[i];
        struct virtblk_req *req = span->req;
        int ret;

        ret = wait_for_completion_until(&req->completion, b->deadline);
        Assert(!ret, "request type %u sector %llu failed to complete (%d)\n",
               b->type, (unsigned long long)b->ios[span->start].sector, ret);
        for (unsigned int j = 0; j < span->count; ++j)
            b->ios[span->start + j].error = req->result;
        virtblk_unmap_pages(b, span->start, span->count);
        virtblk_release(b->blk, req);
    }
    b->nr_spans = 0;
}

static void virtblk_submit_rw(struct virtio_blk *blk, uint32_t type,
                              struct blkio *ios, unsigned int nr)
{
    struct virtblk_batch batch = {
        .blk = blk,
        .direction = type == VIRTIO_BLK_T_IN ? DMA_FROM_DEVICE : DMA_TO_DEVICE,
        .type = type,
    };

    while (nr) {
        unsigned int limit = MIN_T(unsigned int, nr, VIRTIO_BLK_BATCH_MAX);
        unsigned int pos = 0;
        int ret;

        ret = time_deadline_from_ns(VIRTIO_BLK_TIMEOUT_NS, &batch.deadline);
        if (ret) {
            for (unsigned int i = 0; i < nr; ++i)
                ios[i].error = ret;
            return;
        }
        batch.ios = ios;
        batch.limit = limit;
        batch.nr_spans = 0;

        while (pos < limit && batch.nr_spans < VIRTIO_BLK_SLOTS) {
            struct virtblk_req *req;
            unsigned int nr_segs = 0;
            unsigned int count;

            count = virtblk_build_sgs(&batch, pos, &nr_segs);
            if (!count) {
                ++pos;
                continue;
            }
            req = batch.nr_spans ? virtblk_try_reserve(blk, nr_segs + 2)
                                 : virtblk_reserve(blk, nr_segs + 2);
            if (!req) {
                virtblk_unmap_pages(&batch, pos, count);
                break;
            }
            virtblk_enqueue(&batch, req, ios[pos].sector, nr_segs, count);
            batch.spans[batch.nr_spans++] = (struct virtblk_span){
                .req = req,
                .start = pos,
                .count = count,
            };
            pos += count;
        }

        if (batch.nr_spans) {
            vq_kick(blk->vq);
            virtblk_wait_spans(&batch);
        }
        ios += pos;
        nr -= pos;
    }
}

static void virtblk_read(struct blkdev *dev, struct blkio *ios, unsigned int nr)
{
    struct virtio_blk *blk = container_of(dev, struct virtio_blk, bdev);

    virtblk_submit_rw(blk, VIRTIO_BLK_T_IN, ios, nr);
}

static void virtblk_write(struct blkdev *dev, struct blkio *ios,
                          unsigned int nr)
{
    struct virtio_blk *blk = container_of(dev, struct virtio_blk, bdev);

    virtblk_submit_rw(blk, VIRTIO_BLK_T_OUT, ios, nr);
}

static int virtblk_flush(struct blkdev *dev)
{
    struct virtio_blk *blk = container_of(dev, struct virtio_blk, bdev);
    struct virtblk_batch batch = {
        .blk = blk,
        .type = VIRTIO_BLK_T_FLUSH,
    };
    struct virtblk_req *req;
    int ret;

    ret = time_deadline_from_ns(VIRTIO_BLK_TIMEOUT_NS, &batch.deadline);
    if (ret)
        return ret;
    req = virtblk_reserve(blk, 2);
    virtblk_enqueue(&batch, req, 0, 0, 0);
    vq_kick(blk->vq);
    ret = wait_for_completion_until(&req->completion, batch.deadline);
    Assert(!ret, "flush request failed to complete (%d)\n", ret);
    ret = req->result;
    virtblk_release(blk, req);
    return ret;
}

static const struct blkdev_ops virtblk_ops = {
    .read = virtblk_read,
    .write = virtblk_write,
    .flush = virtblk_flush,
};

static void virtblk_done(struct virtqueue *vq)
{
    struct virtblk_req *completed[VIRTIO_BLK_SLOTS];
    struct virtblk_req *req;
    unsigned int count = 0;
    uint32_t written;

    while ((req = vq_get_buf(vq, &written))) {
        if (written != req->expected) {
            req->result = -EIO;
        } else {
            switch (READ_ONCE(req->wire->status)) {
            case VIRTIO_BLK_S_OK:
                req->result = 0;
                break;
            case VIRTIO_BLK_S_UNSUPP:
                req->result = -EOPNOTSUPP;
                break;
            default:
                req->result = -EIO;
                break;
            }
        }
        completed[count++] = req;
    }
    for (unsigned int i = 0; i < count; ++i)
        complete(&completed[i]->completion);
}

static void virtblk_name(struct blkdev *dev, unsigned int index)
{
    char suffix[8];
    char *p = suffix + sizeof(suffix);

    *--p = '\0';
    for (;;) {
        *--p = 'a' + index % 26;
        if (index < 26)
            break;
        index = index / 26 - 1;
    }
    snprintf(dev->name, sizeof(dev->name), "vd%s", p);
}

static int virtblk_probe(struct device *device)
{
    static unsigned int minor;

    struct virtio_dev *dev = to_virtio_device(device);
    struct virtio_blk *blk __free(kfree) = NULL;
    struct virtblk_wire *wire;
    dma_t wire_dma;
    uint32_t limit;
    int ret;

    blk = kmalloc(sizeof(*blk), ALLOC_NOWAIT | ALLOC_ZERO);
    if (!blk)
        return -ENOMEM;
    ret = virtio_config_read64(dev, VIRTIO_BLK_CAPACITY, &blk->bdev.sectors);
    if (ret)
        return ret;
    if (!blk->bdev.sectors)
        return -ENODEV;

    blk->size_max = UINT32_MAX;
    if (dev->features & VIRTIO_BLK_F_SIZE_MAX) {
        ret = virtio_config_read32(dev, VIRTIO_BLK_SIZE_MAX, &limit);
        if (ret)
            return ret;
        if (limit < PAGE_SIZE)
            return -EOPNOTSUPP;
        blk->size_max = limit;
    }
    blk->seg_max = VIRTIO_BLK_MAX_SEGS;
    if (dev->features & VIRTIO_BLK_F_SEG_MAX) {
        ret = virtio_config_read32(dev, VIRTIO_BLK_SEG_MAX, &limit);
        if (ret)
            return ret;
        if (!limit)
            return -EOPNOTSUPP;
        blk->seg_max = MIN(blk->seg_max, limit);
    }
    blk->seg_max = MIN(blk->seg_max, VIRTIO_BLK_QUEUE_SIZE - 2U);

    ret = vq_create(dev, VIRTIO_BLK_QUEUE_SIZE, virtblk_done);
    if (ret)
        return ret;
    wait_queue_init(&blk->available);
    blk->free_descs = VIRTIO_BLK_QUEUE_SIZE;
    wire = dma_alloc_coherent(0, &wire_dma);
    if (!wire)
        return -ENOMEM;
    for (unsigned int i = 0; i < VIRTIO_BLK_SLOTS; ++i) {
        init_completion(&blk->requests[i].completion);
        blk->requests[i].wire = &wire[i];
        blk->requests[i].dma = wire_dma + i * sizeof(*wire);
    }
    blk->vq = dev->vqs[0];
    blk->bdev.ops = &virtblk_ops;
    device->priv = blk;
    ret = virtio_ready(dev);
    if (ret) {
        device->priv = NULL;
        dma_free_coherent(wire);
        return ret;
    }

    virtblk_name(&blk->bdev, minor);
    if (dev->features & VIRTIO_BLK_F_RO)
        blk->bdev.flags |= BLK_RDONLY;
    blk->bdev.dev = MKDEV(240, minor);
    minor++;
    blkdev_register(&blk->bdev);
    pr_info("device: %llu sectors, queue=%u, requests=%u, seg_max=%u\n",
            (unsigned long long)blk->bdev.sectors, VIRTIO_BLK_QUEUE_SIZE,
            VIRTIO_BLK_SLOTS, blk->seg_max);
    keep(blk);
    return 0;
}

static struct virtio_driver virtblk_driver = {
    .drv =
        {
            .name = "virtio-blk",
            .bus = &virtio_bus,
            .probe = virtblk_probe,
        },
    .device_id = VIRTIO_ID_BLOCK,
    .required_features = VIRTIO_BLK_F_FLUSH,
    .features = VIRTIO_BLK_F_SIZE_MAX | VIRTIO_BLK_F_SEG_MAX | VIRTIO_BLK_F_RO,
};

MODULE_DRIVER_INIT(virtblk, 81);
