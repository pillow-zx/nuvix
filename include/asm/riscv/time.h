#ifndef _ASM_RISCV_TIME_H
#define _ASM_RISCV_TIME_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <asm/riscv/csr.h>

static __always_inline uint64_t arch_read_time(void)
{
    return csr_read(time);
}


#ifndef CONFIG_RISCV_ISA_SSTC
#include <asm/riscv/sbi.h>

static inline long arch_set_timer(uint64_t deadline)
{
    return sbi_set_timer(deadline).error;
}
#else
static __always_inline long arch_set_timer(uint64_t deadline)
{
    csr_write(CSR_STIMECMP, deadline);
    return 0;
}
#endif

#endif /* _ASM_RISCV_TIME_H */
