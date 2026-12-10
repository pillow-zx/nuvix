#ifndef _ASM_PMAP_H
#define _ASM_PMAP_H

#if defined(NUVIX_ARCH_RISCV)
#include <asm/riscv/pmap.h>
#else
#error "No supported Nuvix architecture selected"
#endif

#endif /* ifndef _ASM_PMAP_H */
