#ifndef _ASM_RISCV_TLB_H
#define _ASM_RISCV_TLB_H

#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/range.h>
#include <asm/riscv/layout.h>

#define TLB_FLUSH_RANGE_MAX (64 * PAGE_SIZE)

struct mm_struct;

static __always_inline void arch_local_flush_tlb_all(void)
{
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
}

static __always_inline void arch_local_flush_tlb_page(vaddr_t addr)
{
    __asm__ volatile("sfence.vma %0, zero" : : "r"(addr) : "memory");
}

static inline void arch_local_flush_tlb_mm(struct mm_struct *mm)
{
    (void)mm;
    arch_local_flush_tlb_all();
}

static inline void arch_local_flush_tlb_range(struct mm_struct *mm,
                                              struct range range)
{
    (void)mm;
    if (range_empty(range))
        return;
    if (range_len(range) > TLB_FLUSH_RANGE_MAX) {
        arch_local_flush_tlb_all();
        return;
    }
    for (vaddr_t addr = range.start; addr < range.end; addr += PAGE_SIZE)
        arch_local_flush_tlb_page(addr);
}

static __always_inline void arch_local_flush_icache_all(void)
{
    __asm__ volatile("fence.i" ::: "memory");
}

#ifdef CONFIG_SMP
void arch_remote_flush_tlb_mm(struct mm_struct *mm, uint64_t cpumask);
void arch_remote_flush_tlb_range(struct mm_struct *mm, uint64_t cpumask,
                                 struct range range);
void arch_remote_flush_icache_all(void);

#endif /* CONFIG_SMP */

#endif /* _ASM_RISCV_TLB_H */
