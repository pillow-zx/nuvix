#ifndef _ASM_RISCV_TLB_H
#define _ASM_RISCV_TLB_H

#include <nuvix/atomic.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/range.h>
#include <asm/riscv/layout.h>

#define TLB_FLUSH_RANGE_MAX (64 * PAGE_SIZE)

struct pmap;

struct pmap_context {
#ifdef CONFIG_RISCV_ASID
    uint64_t asid;
#endif
};

#ifdef CONFIG_RISCV_ASID
bool asid_enabled(void);
uint16_t asid_of(struct pmap *pmap);
#endif

static inline bool arch_pmap_asid_enabled(void)
{
#ifdef CONFIG_RISCV_ASID
    return asid_enabled();
#else
    return false;
#endif
}

static inline uint16_t arch_pmap_asid(struct pmap *pmap)
{
#ifdef CONFIG_RISCV_ASID
    return asid_of(pmap);
#else
    (void)pmap;
    return 0;
#endif
}

static __always_inline void arch_local_flush_tlb_all(void)
{
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
}

static __always_inline void arch_local_flush_tlb_page(vaddr_t addr)
{
    __asm__ volatile("sfence.vma %0, zero" : : "r"(addr) : "memory");
}

static __always_inline void arch_local_flush_tlb_asid(uint16_t asid)
{
    __asm__ volatile("sfence.vma zero, %0"
                     :
                     : "r"((unsigned long)asid)
                     : "memory");
}

static __always_inline void arch_local_flush_tlb_page_asid(vaddr_t addr,
                                                           uint16_t asid)
{
    __asm__ volatile("sfence.vma %0, %1"
                     :
                     : "r"(addr), "r"((unsigned long)asid)
                     : "memory");
}

static inline void __local_flush_tlb_range(struct range range)
{
    if (range_empty(range))
        return;
    if (range_len(range) > TLB_FLUSH_RANGE_MAX) {
        arch_local_flush_tlb_all();
        return;
    }
    for (vaddr_t addr = range.start; addr < range.end; addr += PAGE_SIZE)
        arch_local_flush_tlb_page(addr);
}

static inline void __local_flush_tlb_range_asid(struct range range,
                                                uint16_t asid)
{
    if (range_empty(range))
        return;
    if (range_len(range) > TLB_FLUSH_RANGE_MAX) {
        arch_local_flush_tlb_asid(asid);
        return;
    }
    for (vaddr_t addr = range.start; addr < range.end; addr += PAGE_SIZE)
        arch_local_flush_tlb_page_asid(addr, asid);
}

static inline void arch_local_flush_tlb_range(struct pmap *pmap,
                                              struct range range)
{
    uint16_t asid = arch_pmap_asid(pmap);

    if (asid)
        __local_flush_tlb_range_asid(range, asid);
    else
        __local_flush_tlb_range(range);
}

static __always_inline void arch_local_flush_icache_all(void)
{
    __asm__ volatile("fence.i" ::: "memory");
}

#ifdef CONFIG_SMP
void arch_remote_flush_tlb_range(struct pmap *pmap, uint64_t cpumask,
                                 struct range range);
void arch_remote_flush_icache_all(void);

#endif /* CONFIG_SMP */

#endif /* _ASM_RISCV_TLB_H */
