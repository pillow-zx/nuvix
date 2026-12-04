#ifndef _NUVIX_TLB_H
#define _NUVIX_TLB_H

#include <nuvix/range.h>
#include <asm/tlb.h>

struct mm_struct;

#define local_flush_tlb_all()            arch_local_flush_tlb_all()
#define local_flush_tlb_page(addr)       arch_local_flush_tlb_page(addr)
#define local_flush_tlb_mm(mm)           arch_local_flush_tlb_mm(mm)
#define local_flush_tlb_range(mm, range) arch_local_flush_tlb_range(mm, range)
#define local_flush_icache_all()         arch_local_flush_icache_all()

#define remote_flush_tlb_mm(mm, mask)    arch_remote_flush_tlb_mm(mm, mask)
#define remote_flush_tlb_range(mm, mask, range)                                \
    arch_remote_flush_tlb_range(mm, mask, range)
#define remote_flush_icache_all() arch_remote_flush_icache_all()

void flush_tlb_mm(struct mm_struct *mm);
void flush_tlb_range(struct mm_struct *mm, struct range range);
void flush_tlb_page(struct mm_struct *mm, vaddr_t addr);
void flush_icache_all(void);

#endif /* _NUVIX_TLB_H */
