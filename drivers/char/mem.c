#include <nuvix/chardev.h>
#include <nuvix/errno.h>
#include <nuvix/fs.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/random.h>
#include <nuvix/task.h>

static loff_t mem_llseek(struct file *file, loff_t offset, int whence)
{
    (void)file;
    (void)offset;
    (void)whence;
    return 0;
}

static ssize_t null_read(struct kiocb *iocb, struct kiov *iov)
{
    (void)iocb;
    (void)iov;
    return 0;
}

static ssize_t null_write(struct kiocb *iocb, struct kiov *iov)
{
    size_t count = iov->count;

    (void)iocb;
    kiov_advance(iov, count);
    return count;
}

static ssize_t zero_read(struct kiocb *iocb, struct kiov *iov)
{
    static const char zeros[256];
    size_t done = 0;

    (void)iocb;
    while (iov->count) {
        size_t count = MIN(iov->count, sizeof(zeros));
        size_t copied = copy_to_kiov(zeros, count, iov);

        done += copied;
        if (copied != count)
            return done ? (ssize_t)done : -EFAULT;
        if (signal_pending(current))
            break;
    }
    return done;
}

static ssize_t full_write(struct kiocb *iocb, struct kiov *iov)
{
    (void)iocb;
    (void)iov;
    return -ENOSPC;
}

static ssize_t random_read(struct kiocb *iocb, struct kiov *iov)
{
    (void)iocb;
    return random_reads(iov);
}

static const struct file_operations null_fops = {
    .read = null_read,
    .write = null_write,
    .llseek = mem_llseek,
};

static const struct file_operations zero_fops = {
    .read = zero_read,
    .write = null_write,
    .llseek = mem_llseek,
};

static const struct file_operations full_fops = {
    .read = zero_read,
    .write = full_write,
    .llseek = mem_llseek,
};

static const struct file_operations random_fops = {
    .read = random_read,
    .llseek = mem_llseek,
};

static struct chardev mem_devices[] = {
    CHARDEV_INIT("null", 0666, MKDEV(1, 3), &null_fops, NULL),
    CHARDEV_INIT("zero", 0666, MKDEV(1, 5), &zero_fops, NULL),
    CHARDEV_INIT("full", 0666, MKDEV(1, 7), &full_fops, NULL),
    CHARDEV_INIT("random", 0444, MKDEV(1, 8), &random_fops, NULL),
    CHARDEV_INIT("urandom", 0444, MKDEV(1, 9), &random_fops, NULL),
};

static int mem_init(void)
{
    for (int i = 0; i < ARRLEN(mem_devices); i++)
        chardev_register(&mem_devices[i]);
    return 0;
}

MODULE_INIT(mem_init, MODULE_ORDER_LATE);
