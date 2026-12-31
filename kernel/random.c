#include <nuvix/random.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/spinlock.h>
#include <nuvix/string.h>
#include <nuvix/syscall.h>
#include <nuvix/task.h>
#include <nuvix/kiov.h>
#include <asm/trap.h>
#include "internal.h"

#define RANDOM_READ_SIZE 256

static struct {
    spinlock_t lock;
    struct chacha20_state state;
    bool ready;
} random = {
    .lock = SPINLOCK_INITIALIZER,
};

void random_seed(const uint8_t seed[CHACHA20_KEY_SIZE])
{
    chacha20_init(&random.state, seed);
    random.ready = true;
}

int random_init(void)
{
    return random.ready ? 0 : -ENODEV;
}

void getrandom(void *buf, size_t len)
{
    uint8_t block[CHACHA20_BLOCK_SIZE];
    uint8_t *out = buf;

    while (len) {
        size_t count = MIN(len, sizeof(block));

        spin_lock(&random.lock);
        chacha20_block(&random.state, block);
        if (!random.state.words[12])
            ++random.state.words[13];
        spin_unlock(&random.lock);
        memcpy(out, block, count);
        out += count;
        len -= count;
    }
}

ssize_t random_reads(struct kiov *iov)
{
    uint8_t buffer[RANDOM_READ_SIZE];
    size_t done = 0;

    while (iov->count) {
        size_t count = MIN(iov->count, sizeof(buffer));
        size_t copied;

        getrandom(buffer, count);
        copied = copy_to_kiov(buffer, count, iov);
        done += copied;
        if (copied != count)
            return done ? (ssize_t)done : -EFAULT;
        if (signal_pending(current))
            break;
    }
    return done;
}

DEFINE_SYSCALL(getrandom, uintptr_t, addr, size_t, len, unsigned int, flags)
{
    struct iovec vec;
    struct kiov iov;

    if (flags & ~(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE))
        return -EINVAL;
    if ((flags & (GRND_RANDOM | GRND_INSECURE)) ==
        (GRND_RANDOM | GRND_INSECURE))
        return -EINVAL;
    len = MIN(len, (size_t)INT32_MAX & ~(PAGE_SIZE - 1));
    vec = (struct iovec){.iov_base = (void *)addr, .iov_len = len};
    kiov_init(&iov, &vec, 1, len, true);
    return random_reads(&iov);
}
