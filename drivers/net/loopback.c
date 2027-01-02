#define pr_fmt(fmt) "lo: " fmt

#include <nuvix/module.h>
#include <nuvix/netdev.h>
#include <nuvix/printk.h>

#define LOOPBACK_MTU 16384U

static int loopback_xmit(struct netdev *dev, struct netbuff *nb)
{
    (void)dev;
    netdev_rx(nb);
    return 0;
}

static const struct netdev_operations loopback_ops = {
    .xmit = loopback_xmit,
};

static struct netdev lo_dev = {
    .name = "lo",
    .flags = IFF_LOOPBACK,
    .mtu = LOOPBACK_MTU,
    .ops = &loopback_ops,
};

static int loopback_init(void)
{
    int ret;

    ret = netdev_register(&lo_dev);
    if (ret)
        return ret;

    pr_info("registered lo (mtu=%u)\n", lo_dev.mtu);
    return 0;
}

MODULE_INIT(loopback_init, MODULE_ORDER_LATE);
