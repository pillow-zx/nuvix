#ifndef _NUVIX_BITMAP_H
#define _NUVIX_BITMAP_H

#include <nuvix/bitops.h>
#include <nuvix/ctypes.h>
#include <nuvix/math.h>
#include <nuvix/string.h>

#define BITS_TO_LONGS(nbits)                                                   \
    ((nbits) / BITS_PER_LONG + !!((nbits) % BITS_PER_LONG))
#define DECLARE_BITMAP(name, nbits)   unsigned long name[BITS_TO_LONGS(nbits)]
#define BIT_WORD(nr)                  ((nr) / BITS_PER_LONG)
#define BIT_MASK(nr)                  (1UL << ((nr) % BITS_PER_LONG))

#define BITMAP_FIRST_WORD_MASK(start) (~0UL << ((start) & (BITS_PER_LONG - 1)))
#define BITMAP_LAST_WORD_MASK(nbits)  (~0UL >> (-(nbits) & (BITS_PER_LONG - 1)))

static inline void set_bit(unsigned long nr, unsigned long *map)
{
    map[BIT_WORD(nr)] |= BIT_MASK(nr);
}

static inline void clear_bit(unsigned long nr, unsigned long *map)
{
    map[BIT_WORD(nr)] &= ~BIT_MASK(nr);
}

static inline bool test_bit(unsigned long nr, const unsigned long *map)
{
    return !!(map[BIT_WORD(nr)] & BIT_MASK(nr));
}

static inline void bitmap_zero(unsigned long *dst, unsigned long nbits)
{
    unsigned long nwords = BITS_TO_LONGS(nbits);

    if (nwords)
        memset(dst, 0, nwords * sizeof(unsigned long));
}

static inline void bitmap_copy(unsigned long *dst, const unsigned long *src,
                               unsigned long nbits)
{
    unsigned long nwords = BITS_TO_LONGS(nbits);

    if (nwords)
        memcpy(dst, src, nwords * sizeof(unsigned long));
    if (nbits % BITS_PER_LONG)
        dst[nwords - 1] &= BITMAP_LAST_WORD_MASK(nbits);
}

static inline void bitmap_and(unsigned long *dst, const unsigned long *src1,
                              const unsigned long *src2, unsigned long nbits)
{
    unsigned long nwords = BITS_TO_LONGS(nbits);

    for (unsigned long i = 0; i < nwords; i++)
        dst[i] = src1[i] & src2[i];
    if (nbits % BITS_PER_LONG)
        dst[nwords - 1] &= BITMAP_LAST_WORD_MASK(nbits);
}

static inline void bitmap_or(unsigned long *dst, const unsigned long *src1,
                             const unsigned long *src2, unsigned long nbits)
{
    unsigned long nwords = BITS_TO_LONGS(nbits);

    for (unsigned long i = 0; i < nwords; i++)
        dst[i] = src1[i] | src2[i];
    if (nbits % BITS_PER_LONG)
        dst[nwords - 1] &= BITMAP_LAST_WORD_MASK(nbits);
}

static inline unsigned long bitmap_weight(const unsigned long *map,
                                          unsigned long nbits)
{
    unsigned long full = nbits / BITS_PER_LONG;
    unsigned long weight = 0;

    for (unsigned long i = 0; i < full; i++)
        weight += hweight_long(map[i]);
    if (nbits % BITS_PER_LONG)
        weight += hweight_long(map[full] & BITMAP_LAST_WORD_MASK(nbits));
    return weight;
}

static inline unsigned long __find_next_bit(const unsigned long *map,
                                            unsigned long nbits,
                                            unsigned long start,
                                            unsigned long invert)
{
    unsigned long nwords;
    unsigned long idx;
    unsigned long word;

    if (start >= nbits)
        return nbits;

    nwords = BITS_TO_LONGS(nbits);
    idx = BIT_WORD(start);
    word = (map[idx] ^ invert) & BITMAP_FIRST_WORD_MASK(start);
    while (!word) {
        if (++idx >= nwords)
            return nbits;
        word = (map[idx] ^ invert);
    }

    return MIN(idx * BITS_PER_LONG + __ffs(word), nbits);
}

static inline unsigned long find_next_bit(const unsigned long *map,
                                          unsigned long nbits,
                                          unsigned long start)
{
    return __find_next_bit(map, nbits, start, 0UL);
}

static inline unsigned long find_next_zero_bit(const unsigned long *map,
                                               unsigned long nbits,
                                               unsigned long start)
{
    return __find_next_bit(map, nbits, start, ~0UL);
}

static inline unsigned long find_last_bit(const unsigned long *map,
                                          unsigned long nbits)
{
    unsigned long idx;
    unsigned long word;

    if (!nbits)
        return nbits;

    idx = BITS_TO_LONGS(nbits) - 1;
    word = map[idx] & BITMAP_LAST_WORD_MASK(nbits);
    while (!word) {
        if (!idx)
            return nbits;
        word = map[--idx];
    }

    return idx * BITS_PER_LONG + __fls(word);
}

static inline unsigned long find_first_bit(const unsigned long *map,
                                           unsigned long nbits)
{
    return find_next_bit(map, nbits, 0);
}

static inline unsigned long find_first_zero_bit(const unsigned long *map,
                                                unsigned long nbits)
{
    return find_next_zero_bit(map, nbits, 0);
}

#define for_each_set_bit(bit, map, nbits)                                      \
    for ((bit) = find_first_bit((map), (nbits)); (bit) < (nbits);              \
         (bit) = find_next_bit((map), (nbits), (bit) + 1))

#define for_each_clear_bit(bit, map, nbits)                                    \
    for ((bit) = find_first_zero_bit((map), (nbits)); (bit) < (nbits);         \
         (bit) = find_next_zero_bit((map), (nbits), (bit) + 1))

#endif /* _NUVIX_BITMAP_H */
