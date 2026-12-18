#include <nuvix/ctypes.h>
#include <nuvix/errno.h>
#include <nuvix/printk.h>

#ifdef CONFIG_TRACE_SYSRING
#include <nuvix/math.h>
#include <nuvix/alloc.h>
#include <nuvix/spinlock.h>
#include <nuvix/syscall.h>
#include <nuvix/uaccess.h>
#include <asm/trap.h>

#define SYSRING_SIZE              16384U

#define SYSLOG_ACTION_READ_ALL    3
#define SYSLOG_ACTION_SIZE_BUFFER 10

static struct {
    spinlock_t lock;
    unsigned int next;
    unsigned int used;
    char buffer[SYSRING_SIZE];
} sysring = {
    .lock = SPINLOCK_INITIALIZER,
};

static void sysring_write(const char *buf, unsigned int len)
{
    unsigned long flags;

    spin_lock_irqsave(&sysring.lock, flags);
    for (unsigned int i = 0; i < len; ++i) {
        sysring.buffer[sysring.next] = buf[i];
        sysring.next = (sysring.next + 1) % SYSRING_SIZE;
    }
    sysring.used = MIN(sysring.used + len, SYSRING_SIZE);
    spin_unlock_irqrestore(&sysring.lock, flags);
}

DEFINE_SYSCALL(syslog, int, type, char *, buf, int, len)
{
    char *snapshot __free(kfree) = NULL;
    unsigned long flags;
    unsigned int count;
    unsigned int start;

    switch (type) {
    case SYSLOG_ACTION_SIZE_BUFFER:
        return SYSRING_SIZE;
    case SYSLOG_ACTION_READ_ALL:
        break;
    default:
        return -EINVAL;
    }

    if (!buf || len < 0)
        return -EINVAL;
    if (!len)
        return 0;
    if (!access_ok(buf, (size_t)len))
        return -EFAULT;

    count = MIN((unsigned int)len, SYSRING_SIZE);
    snapshot = kmalloc(count, ALLOC_WAIT);
    if (!snapshot)
        return -ENOMEM;

    spin_lock_irqsave(&sysring.lock, flags);
    count = MIN(count, sysring.used);
    start = (sysring.next + SYSRING_SIZE - count) % SYSRING_SIZE;
    for (unsigned int i = 0; i < count; ++i)
        snapshot[i] = sysring.buffer[(start + i) % SYSRING_SIZE];
    spin_unlock_irqrestore(&sysring.lock, flags);

    if (copy_to_user(buf, snapshot, count))
        return -EFAULT;
    return count;
}
#endif

int vprintk(const char *fmt, va_list args)
{
    char buf[1024];
    int len;
    int out_len;

    len = vsnprintf(buf, sizeof(buf), fmt, args);
    if (len < 0)
        return len;
    out_len = len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1;

    IFDEF(CONFIG_TRACE_SYSRING, if (out_len > 0) sysring_write(buf, out_len));

    for (int i = 0; i < out_len; ++i) {
        if (buf[i] == '\n')
            putchar('\r');
        putchar((unsigned char)buf[i]);
    }
    return out_len;
}

int printk(const char *fmt, ...)
{
    va_list args;
    int len;

    va_start(args, fmt);
    len = vprintk(fmt, args);
    va_end(args);
    return len;
}
