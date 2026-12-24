#include <nuvix/alloc.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/string.h>

#include "tcp.h"

int tcp_ring_alloc(struct tcp_ring *r, uint32_t cap, unsigned long alloc_flags)
{
    uint32_t size = CLAMP(cap, TCP_MSS_MAX, TCP_RING_MAX);
    uint8_t *buf;

    if (r->buf)
        return 0;

    buf = kmalloc(size, alloc_flags);
    if (!buf)
        return -ENOMEM;

    r->buf = buf;
    r->cap = size;
    r->head = 0;
    r->len = 0;
    return 0;
}

void tcp_ring_free(struct tcp_ring *r)
{
    kfree(r->buf);
    r->buf = NULL;
    r->cap = 0;
    r->head = 0;
    r->len = 0;
}

uint32_t tcp_ring_write(struct tcp_ring *r, const uint8_t *src, uint32_t len)
{
    uint32_t avail = tcp_ring_space(r);
    uint32_t n = MIN(len, avail);
    uint32_t tail;
    uint32_t first;

    if (!n)
        return 0;

    tail = (r->head + r->len) % r->cap;
    first = MIN(n, r->cap - tail);
    memcpy(r->buf + tail, src, first);
    if (n > first)
        memcpy(r->buf, src + first, n - first);
    r->len += n;
    return n;
}

uint32_t tcp_ring_peek(const struct tcp_ring *r, uint32_t off, uint8_t *dst,
                       uint32_t len)
{
    uint32_t n;
    uint32_t pos;
    uint32_t first;

    if (off >= r->len)
        return 0;

    n = MIN(len, r->len - off);
    if (!n)
        return 0;

    pos = (r->head + off) % r->cap;
    first = MIN(n, r->cap - pos);
    memcpy(dst, r->buf + pos, first);
    if (n > first)
        memcpy(dst + first, r->buf, n - first);
    return n;
}

uint32_t tcp_ring_consume(struct tcp_ring *r, uint32_t len)
{
    uint32_t n = MIN(len, r->len);

    if (!n)
        return 0;

    r->head = (r->head + n) % r->cap;
    r->len -= n;
    if (!r->len)
        r->head = 0;
    return n;
}

uint32_t tcp_ring_read(struct tcp_ring *r, uint8_t *dst, uint32_t len)
{
    uint32_t n = tcp_ring_peek(r, 0, dst, len);

    tcp_ring_consume(r, n);
    return n;
}
