#ifndef _NUVIX_BYTEORDER_H
#define _NUVIX_BYTEORDER_H

#include <nuvix/bitops.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__

#define __LITTLE_ENDIAN

static __always_inline __const __le16 cpu_to_le16(uint16_t x)
{
    return (__le16)x;
}

static __always_inline __const uint16_t le16_to_cpu(__le16 x)
{
    return (uint16_t)x;
}

static __always_inline __const __le32 cpu_to_le32(uint32_t x)
{
    return (__le32)x;
}

static __always_inline __const uint32_t le32_to_cpu(__le32 x)
{
    return (uint32_t)x;
}

static __always_inline __const __le64 cpu_to_le64(uint64_t x)
{
    return (__le64)x;
}

static __always_inline __const uint64_t le64_to_cpu(__le64 x)
{
    return (uint64_t)x;
}

static __always_inline __const __be16 cpu_to_be16(uint16_t x)
{
    return (__be16)bswap16(x);
}

static __always_inline __const uint16_t be16_to_cpu(__be16 x)
{
    return bswap16((uint16_t)x);
}

static __always_inline __const __be32 cpu_to_be32(uint32_t x)
{
    return (__be32)bswap32(x);
}

static __always_inline __const uint32_t be32_to_cpu(__be32 x)
{
    return bswap32((uint32_t)x);
}

static __always_inline __const __be64 cpu_to_be64(uint64_t x)
{
    return (__be64)bswap64(x);
}

static __always_inline __const uint64_t be64_to_cpu(__be64 x)
{
    return bswap64((uint64_t)x);
}

#elif __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__

#define __BIG_ENDIAN

static __always_inline __const __le16 cpu_to_le16(uint16_t x)
{
    return (__le16)bswap16(x);
}

static __always_inline __const uint16_t le16_to_cpu(__le16 x)
{
    return bswap16((uint16_t)x);
}

static __always_inline __const __le32 cpu_to_le32(uint32_t x)
{
    return (__le32)bswap32(x);
}

static __always_inline __const uint32_t le32_to_cpu(__le32 x)
{
    return bswap32((uint32_t)x);
}

static __always_inline __const __le64 cpu_to_le64(uint64_t x)
{
    return (__le64)bswap64(x);
}

static __always_inline __const uint64_t le64_to_cpu(__le64 x)
{
    return bswap64((uint64_t)x);
}

static __always_inline __const __be16 cpu_to_be16(uint16_t x)
{
    return (__be16)x;
}

static __always_inline __const uint16_t be16_to_cpu(__be16 x)
{
    return (uint16_t)x;
}

static __always_inline __const __be32 cpu_to_be32(uint32_t x)
{
    return (__be32)x;
}

static __always_inline __const uint32_t be32_to_cpu(__be32 x)
{
    return (uint32_t)x;
}

static __always_inline __const __be64 cpu_to_be64(uint64_t x)
{
    return (__be64)x;
}

static __always_inline __const uint64_t be64_to_cpu(__be64 x)
{
    return (uint64_t)x;
}

#else
#error "Unsupported byte order"
#endif

static __always_inline __const __be16 htons(uint16_t x)
{
    return cpu_to_be16(x);
}

static __always_inline __const uint16_t ntohs(__be16 x)
{
    return be16_to_cpu(x);
}

static __always_inline __const __be32 htonl(uint32_t x)
{
    return cpu_to_be32(x);
}

static __always_inline __const uint32_t ntohl(__be32 x)
{
    return be32_to_cpu(x);
}

#endif /* _NUVIX_BYTEORDER_H */
