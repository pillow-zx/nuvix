#ifndef _ASM_BITOPS_H
#define _ASM_BITOPS_H

#if defined(NUVIX_ARCH_RISCV)
#include <asm/riscv/bitops.h>
#else
#error "No supported Nuvix architecture selected"
#endif

#endif /* ifndef _ASM_BITOPS_H */
