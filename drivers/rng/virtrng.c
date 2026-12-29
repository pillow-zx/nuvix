#define pr_fmt(fmt) "virtrng: " fmt

#include <nuvix/random.h>
#include <nuvix/completion.h>
#include <nuvix/time.h>
#include <nuvix/module.h>
#include <nuvix/virtio.h>
#include <nuvix/virtqueue.h>
#include <nuvix/assert.h>
#include <nuvix/dma.h>
#include <nuvix/errno.h>
#include <nuvix/printk.h>

#define VIRTIO_RNG_QUEUE_SIZE 1
#define VIRTIO_RNG_TIMEOUT_NS (30ULL * NSEC_PER_SEC)

struct virtrng_request {
    struct completion done;
    uint32_t written;
};

static void virtrng_done(struct virtqueue *vq)
{
    uint32_t len;
    struct virtrng_request *req = vq_get_buf(vq, &len);

    if (req) {
        req->written = len;
        complete(&req->done);
    }
}

static int virtrng_probe(struct device *device)
{
    struct virtio_dev *dev = to_virtio_device(device);
    struct virtqueue *vq;
    struct virtrng_request req;
    uint64_t deadline;
    dma_t buffer_dma;
    void *buffer;
    uint32_t received = 0;
    int ret;

    init_completion(&req.done);
    ret = vq_create(dev, VIRTIO_RNG_QUEUE_SIZE, virtrng_done);
    if (ret)
        return ret;
    vq = dev->vqs[0];
    buffer = dma_alloc_coherent(0, &buffer_dma);
    if (!buffer)
        return -ENOMEM;
    ret = time_deadline_from_ns(VIRTIO_RNG_TIMEOUT_NS, &deadline);
    if (!ret)
        ret = virtio_ready(dev);
    if (ret) {
        dma_free_coherent(buffer);
        return ret;
    }
    while (received < CHACHA20_KEY_SIZE) {
        struct vq_sg sg = {
            .addr = buffer_dma + received,
            .len = CHACHA20_KEY_SIZE - received,
        };

        ret = vq_add(vq, &sg, 0, 1, &req);
        Assert(!ret, "entropy request lacked virtqueue capacity (%d)\n", ret);
        vq_kick(vq);
        if (wait_for_completion_until(&req.done, deadline))
            panic("entropy request timed out\n");
        Assert(req.written && req.written <= sg.len,
               "invalid entropy response length %u\n", req.written);
        received += req.written;
    }
    random_seed(buffer);
    dma_free_coherent(buffer);
    pr_info("device: queue=%u\n", VIRTIO_RNG_QUEUE_SIZE);
    return 0;
}

static struct virtio_driver virtrng_driver = {
    .drv =
        {
            .name = "virtio-rng",
            .bus = &virtio_bus,
            .probe = virtrng_probe,
        },
    .device_id = VIRTIO_ID_RNG,
};

MODULE_DRIVER_INIT(virtrng, 82);
