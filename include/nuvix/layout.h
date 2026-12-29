#ifndef _NUVIX_LAYOUT_H
#define _NUVIX_LAYOUT_H

#include <asm/layout.h>

#define __va(addr) (LINEAR_VBASE + ((addr) - LINEAR_PBASE))

#define __pa(addr) (LINEAR_PBASE + ((addr) - LINEAR_VBASE))

#ifndef __ASSEMBLER__
#include <nuvix/ctypes.h>

static inline bool linear_range_valid(paddr_t base, uint64_t size)
{
    return size <= LINEAR_SIZE && base - LINEAR_PBASE <= LINEAR_SIZE - size;
}
#endif

#endif /* ifndef _NUVIX_LAYOUT_H */
