#ifndef _ASM_RISCV_BITOPS_H
#define _ASM_RISCV_BITOPS_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>

#ifdef CONFIG_RISCV_ISA_ZBB

#ifndef __riscv_zbb
#error "CONFIG_RISCV_ISA_ZBB requires Zbb toolchain support"
#endif

#define __HAVE_ARCH_FFS
#define __HAVE_ARCH_FLS
#define __HAVE_ARCH_HWEIGHT
#define __HAVE_ARCH_BSWAP

static __always_inline __const unsigned int ffs(uint32_t x)
{
    return x ? (unsigned int)__builtin_ctz(x) + 1 : 0;
}

static __always_inline __const unsigned int ffs64(uint64_t x)
{
    return x ? (unsigned int)__builtin_ctzll(x) + 1 : 0;
}

static __always_inline __const unsigned int fls(uint32_t x)
{
    return x ? 32U - (unsigned int)__builtin_clz(x) : 0;
}

static __always_inline __const unsigned int fls64(uint64_t x)
{
    return x ? 64U - (unsigned int)__builtin_clzll(x) : 0;
}

static __always_inline __const unsigned int hweight32(uint32_t x)
{
    return (unsigned int)__builtin_popcount(x);
}

static __always_inline __const unsigned int hweight64(uint64_t x)
{
    return (unsigned int)__builtin_popcountll(x);
}

static __always_inline __const uint16_t bswap16(uint16_t x)
{
    return __builtin_bswap16(x);
}

static __always_inline __const uint32_t bswap32(uint32_t x)
{
    return __builtin_bswap32(x);
}

static __always_inline __const uint64_t bswap64(uint64_t x)
{
    return __builtin_bswap64(x);
}

#endif

#endif /* ifndef _ASM_RISCV_BITOPS_H */
