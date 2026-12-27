#ifndef _NUVIX_NET_INET_H
#define _NUVIX_NET_INET_H

#include <nuvix/byteorder.h>
#include <nuvix/ctypes.h>

#define IPPROTO_IP   0U
#define IPPROTO_ICMP 1U
#define IPPROTO_TCP  6U
#define IPPROTO_UDP  17U
#define IPPROTO_RAW  255U

/*
 * ============================================================================
 *  Internet checksum (RFC 1071)  --  word-wide one's-complement arithmetic
 * ============================================================================
 *
 * The Internet checksum is the bitwise complement of the 16-bit
 * one's-complement sum of big-endian 16-bit words:
 *
 *      want = (b0<<8 | b1) + (b2<<8 | b3) + ... + (odd_len ? b_last<<8 : 0)
 *             (all additions modulo 2^16 - 1, with end-around carry)
 *
 * The helpers below avoid a slow byte-by-byte loop by relying on three
 * properties of one's-complement addition:
 *
 * ----------------------------------------------------------------------------
 *  1. Associativity and deferred folding
 * ----------------------------------------------------------------------------
 *
 * Carries do not need to be folded after every 16-bit word.  We can accumulate
 * full 64-bit native words into `acc` and fold all high bits back into the
 * low 16 bits once at the end.  Because
 *
 *      2^64 = (2^16)^4  ≡  1^4  =  1   (mod 2^16 - 1)
 *
 * wrapping a carry out of bit 63 back into bit 0 preserves the exact 16-bit
 * one's-complement result, while carries crossing internal 16-bit boundaries
 * (15->16, 31->32, 47->48) simply wait in the upper bits until folding.
 *
 * ----------------------------------------------------------------------------
 *  2. Endianness invariance and odd-address alignment (zero #ifdefs)
 * ----------------------------------------------------------------------------
 *
 * One's-complement addition commutes with swapping the two bytes of every
 * 16-bit lane (up to swapping the final 16-bit result once).  We can
 * therefore load words in native byte order inside the loop and fix the byte
 * orientation once at the end:
 *
 *   Case A: even start address (odd == false)
 *     Logical pairs stay aligned with native 16-bit lanes:
 *       LE memory [b0, b1, b2, b3] -> LE word lanes [b0|b1<<8, b2|b3<<8]
 *       BE memory [b0, b1, b2, b3] -> BE word lanes [b0<<8|b1, b2<<8|b3]
 *     Any trailing single byte sits at an even index (high byte in BE, low
 *     byte in LE); le16_to_cpu(*p) produces 0x00bb on LE and 0xbb00 on BE.
 *     be16_to_cpu() at the end swaps on LE and is a no-op on BE.
 *
 *   Case B: odd start address (odd == true)
 *     Consuming b0 first aligns p to 2 bytes, shifting every remaining word
 *     load by 1 byte relative to the logical 16-bit pairs:
 *       [b0] | [b1, b2] | [b3, b4] | ...
 *     Every loaded halfword now holds [orig_odd, orig_even] instead of
 *     [orig_even, orig_odd] -- i.e. byte-swapped relative to Case A:
 *       - head b0 (orig_even): be16_to_cpu(*p++) -> 0xbb00 on LE, 0x00bb on BE
 *       - tail byte (orig_odd): le16_to_cpu(*p)  -> 0x00bb on LE, 0xbb00 on BE
 *     be16_to_cpu() followed by bswap16() when `odd` gives the exact net fix:
 *       LE, !odd -> bswap16          BE, !odd -> identity
 *       LE,  odd -> identity         BE,  odd -> bswap16
 *
 * ----------------------------------------------------------------------------
 *  3. Numeric trace (odd start, bytes [0x12, 0x34, 0x56, 0x78, 0x9a])
 * ----------------------------------------------------------------------------
 *
 *   Expected BE sum:
 *      0x1234 + 0x5678 + 0x9a00 = 0x102ac  ->  fold16 ->  0x02ad
 *
 *   Little-endian execution (odd = true):
 *      head  : be16_to_cpu(0x12)              = 0x1200
 *      word  : *(uint32_t *){34,56,78,9a}     = 0x9a785634
 *      acc   : 0x1200 + 0x9a785634            = 0x9a786834
 *      fold16: 0x6834 + 0x9a78 = 0x102ac      -> 0x02ac + 1 = 0x02ad
 *      output: bswap16(be16_to_cpu(0x02ad))   = bswap16(0xad02) = 0x02ad
 *
 *   Big-endian execution (odd = true):
 *      head  : be16_to_cpu(0x12)              = 0x0012
 *      word  : *(uint32_t *){34,56,78,9a}     = 0x3456789a
 *      acc   : 0x0012 + 0x3456789a            = 0x345678ac
 *      fold16: 0x78ac + 0x3456                = 0xad02
 *      output: bswap16(be16_to_cpu(0xad02))   = bswap16(0xad02) = 0x02ad
 *
 * ----------------------------------------------------------------------------
 *  4. Alignment progression (guarantees every cast is naturally aligned)
 * ----------------------------------------------------------------------------
 *
 *      p: arbitrary -> [1B if &1] -> [2B if &2] -> [4B if &4] -> 8B loop
 *                   -> [4B tail]  -> [2B tail]  -> [1B tail]
 *
 * Each prologue step runs only when `len` is large enough; if `len` runs out
 * early, all wider steps are skipped so no unaligned dereference can occur.
 */

/*
 * inet_cksum_add64 - add a 64-bit value with end-around carry.
 *
 * If `acc + w` wraps modulo 2^64, since `acc <= 2^64 - 1`, the wrapped sum
 * satisfies `acc_new = acc + w - 2^64 <= w - 1 < w <= 2^64 - 1`.  Thus
 * `acc < w` detects the carry exactly and adding 1 can never overflow again.
 */
static inline uint64_t inet_cksum_add64(uint64_t acc, uint64_t w)
{
    acc += w;
    return acc + (acc < w);
}

/*
 * inet_cksum_fold16 - fold a 64-bit accumulator into 16 bits.
 *
 * Repeatedly adds the bits above bit 15 back into the low 16 bits.  Even for
 * the worst-case input 0xffffffffffffffff, this finishes in 4 iterations:
 *   0xffff + 0xffffffffffff = 0x100000000fffe
 *   0xfffe + 0x100000000    = 0x10000fffe
 *   0xfffe + 0x10000        = 0x1fffe
 *   0xfffe + 0x1            = 0xffff
 */
static inline uint16_t inet_cksum_fold16(uint64_t acc)
{
    while (acc >> 16)
        acc = (acc & 0xffffULL) + (acc >> 16);
    return (uint16_t)acc;
}

/*
 * inet_cksum_partial - accumulate `data[0..len-1]` onto an existing `sum`.
 *
 * Returns a partial sum in host-order big-endian 16-bit lane convention
 * without inverting or calling htons(), so callers can chain multiple chunks
 * (e.g. pseudo-header + transport payload) before calling __inet_cksum().
 */
static inline uint32_t inet_cksum_partial(const void *data, size_t len,
                                          uint32_t sum)
{
    const uint8_t *p = data;
    uint64_t acc = 0;
    bool odd = false;
    uint16_t fold;

    if (!len)
        return sum;

    /*
     * Prologue: align `p` up to 8 bytes.  Plain `+=` cannot overflow here
     * because the maximum total added before the loop is
     * 0xff00 + 0xffff + 0xffffffff = 0x10001feff << UINT64_MAX.
     */
    if ((uintptr_t)p & 1U) {
        odd = true;
        acc += be16_to_cpu(*p++);
        len--;
    }
    if (((uintptr_t)p & 2U) && len >= 2) {
        acc += *(const uint16_t *)p;
        p += 2;
        len -= 2;
    }
    if (((uintptr_t)p & 4U) && len >= 4) {
        acc += *(const uint32_t *)p;
        p += 4;
        len -= 4;
    }

    /* Main 8-byte aligned loop. */
    while (len >= 8) {
        acc = inet_cksum_add64(acc, *(const uint64_t *)p);
        p += 8;
        len -= 8;
    }

    /*
     * Tail: remaining `len` is in [0, 7], so each branch executes at most
     * once.  Keep using inet_cksum_add64() because `acc` may already be
     * UINT64_MAX after the main loop.
     */
    if (len >= 4) {
        acc = inet_cksum_add64(acc, *(const uint32_t *)p);
        p += 4;
        len -= 4;
    }
    if (len >= 2) {
        acc = inet_cksum_add64(acc, *(const uint16_t *)p);
        p += 2;
        len -= 2;
    }
    if (len)
        acc = inet_cksum_add64(acc, le16_to_cpu(*p));

    /* Fold to 16 bits, restore big-endian lane order, and merge into `sum`. */
    fold = be16_to_cpu(inet_cksum_fold16(acc));
    return sum + (odd ? bswap16(fold) : fold);
}

/* Finalize a host-order partial sum: fold, complement, convert to BE16. */
static inline __be16 __inet_cksum(uint32_t sum)
{
    return htons((uint16_t)~inet_cksum_fold16(sum));
}

static inline __be16 inet_cksum(const void *data, size_t len)
{
    return __inet_cksum(inet_cksum_partial(data, len, 0));
}

/*
 * inet_cksum_pseudo - checksum a transport payload with its IPv4 pseudo-header.
 *
 * UDP/TCP include a virtual 12-byte header (src, dst, 0, proto, len) that is
 * never transmitted on the wire.  We seed `sum` with its host-order 16-bit
 * words directly so inet_cksum_partial() can continue with the payload.
 */
static inline __be16 inet_cksum_pseudo(__be32 src, __be32 dst, uint8_t proto,
                                       const void *data, size_t len)
{
    uint32_t s = ntohl(src);
    uint32_t d = ntohl(dst);
    uint32_t sum = (s >> 16) + (s & 0xffffU) + (d >> 16) + (d & 0xffffU) +
                   proto + (uint32_t)len;

    return __inet_cksum(inet_cksum_partial(data, len, sum));
}

#endif /* _NUVIX_NET_INET_H */
