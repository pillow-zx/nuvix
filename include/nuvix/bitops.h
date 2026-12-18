#ifndef _NUVIX_BITOPS_H
#define _NUVIX_BITOPS_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <asm/bitops.h>

#define BITS_PER_LONG (__CHAR_BIT__ * sizeof(unsigned long))

#define ZERO          (0UL)
#define BIT(n)        (1UL << (n))
#define BIT_ULL(n)    (1ULL << (n))

#define GENMASK(h, l)                                                          \
    (((~0UL) << (l)) & (~0UL >> (sizeof(unsigned long) * 8 - 1 - (h))))

#define BIT_SET(v, n)   ((v) |= BIT(n))
#define BIT_CLEAR(v, n) ((v) &= ~BIT(n))
#define BIT_TEST(v, n)  (!!((v) & BIT(n)))

#ifndef __HAVE_ARCH_FFS
static __always_inline __const unsigned int ffs(uint32_t x)
{
    unsigned int r = 1;

    if (!x)
        return 0;
    if (!(x & 0x0000ffffu)) {
        x >>= 16;
        r += 16;
    }
    if (!(x & 0x000000ffu)) {
        x >>= 8;
        r += 8;
    }
    if (!(x & 0x0000000fu)) {
        x >>= 4;
        r += 4;
    }
    if (!(x & 0x00000003u)) {
        x >>= 2;
        r += 2;
    }
    if (!(x & 0x00000001u))
        r += 1;
    return r;
}

static __always_inline __const unsigned int ffs64(uint64_t x)
{
    uint32_t lo = (uint32_t)x;

    if (!x)
        return 0;
    if (lo)
        return ffs(lo);
    return ffs((uint32_t)(x >> 32)) + 32;
}
#endif

static __always_inline __const unsigned int ffsl(unsigned long x)
{
    if (sizeof(x) == 8)
        return ffs64(x);
    return ffs((uint32_t)x);
}

#ifndef __HAVE_ARCH_FLS
static __always_inline __const unsigned int fls(uint32_t x)
{
    unsigned int r = 32;

    if (!x)
        return 0;
    if (!(x & 0xffff0000u)) {
        x <<= 16;
        r -= 16;
    }
    if (!(x & 0xff000000u)) {
        x <<= 8;
        r -= 8;
    }
    if (!(x & 0xf0000000u)) {
        x <<= 4;
        r -= 4;
    }
    if (!(x & 0xc0000000u)) {
        x <<= 2;
        r -= 2;
    }
    if (!(x & 0x80000000u))
        r -= 1;
    return r;
}

static __always_inline __const unsigned int fls64(uint64_t x)
{
    uint32_t hi = (uint32_t)(x >> 32);

    if (hi)
        return fls(hi) + 32;
    return fls((uint32_t)x);
}
#endif

static __always_inline __const unsigned int flsl(unsigned long x)
{
    if (sizeof(x) == 8)
        return fls64(x);
    return fls((uint32_t)x);
}

static __always_inline __const unsigned long __ffs(unsigned long word)
{
    return ffsl(word) - 1;
}

static __always_inline __const unsigned long __fls(unsigned long word)
{
    return flsl(word) - 1;
}

static __always_inline __const unsigned int ctz32(uint32_t x)
{
    return x ? ffs(x) - 1 : 32;
}

static __always_inline __const unsigned int ctz64(uint64_t x)
{
    return x ? ffs64(x) - 1 : 64;
}

static __always_inline __const unsigned int clz32(uint32_t x)
{
    return 32 - fls(x);
}

static __always_inline __const unsigned int clz64(uint64_t x)
{
    return 64 - fls64(x);
}

static __always_inline __const unsigned int ilog2(unsigned long n)
{
    return flsl(n) - 1;
}

static __always_inline __const unsigned int order_base_2(unsigned long n)
{
    return n > 1 ? flsl(n - 1) : 0;
}

#ifndef __HAVE_ARCH_HWEIGHT
static __always_inline __const unsigned int hweight32(uint32_t x)
{
    x -= (x >> 1) & 0x55555555u;
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    x = (x + (x >> 4)) & 0x0f0f0f0fu;
    return (x * 0x01010101u) >> 24;
}

static __always_inline __const unsigned int hweight64(uint64_t x)
{
    x -= (x >> 1) & 0x5555555555555555ULL;
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0f0f0f0f0f0f0f0fULL;
    return (unsigned int)((x * 0x0101010101010101ULL) >> 56);
}
#endif

static __always_inline __const unsigned int hweight_long(unsigned long x)
{
    if (sizeof(x) == 8)
        return hweight64(x);
    return hweight32((uint32_t)x);
}

static __always_inline __const uint32_t rol32(uint32_t word, unsigned int shift)
{
    return (word << (shift & 31)) | (word >> ((-shift) & 31));
}

static __always_inline __const uint32_t ror32(uint32_t word, unsigned int shift)
{
    return (word >> (shift & 31)) | (word << ((-shift) & 31));
}

static __always_inline __const uint64_t rol64(uint64_t word, unsigned int shift)
{
    return (word << (shift & 63)) | (word >> ((-shift) & 63));
}

static __always_inline __const uint64_t ror64(uint64_t word, unsigned int shift)
{
    return (word >> (shift & 63)) | (word << ((-shift) & 63));
}

#ifndef __HAVE_ARCH_BSWAP
static __always_inline __const uint16_t bswap16(uint16_t x)
{
    return (uint16_t)((x >> 8) | (x << 8));
}

static __always_inline __const uint32_t bswap32(uint32_t x)
{
    return ((x & 0x000000ffu) << 24) | ((x & 0x0000ff00u) << 8) |
           ((x & 0x00ff0000u) >> 8) | ((x & 0xff000000u) >> 24);
}

static __always_inline __const uint64_t bswap64(uint64_t x)
{
    return ((uint64_t)bswap32((uint32_t)x) << 32) |
           (uint64_t)bswap32((uint32_t)(x >> 32));
}
#endif

#endif /* ifndef _NUVIX_BITOPS_H */
