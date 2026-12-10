#ifndef _NUVIX_TLB_H
#define _NUVIX_TLB_H

#include <nuvix/range.h>
#include <asm/tlb.h>

struct pmap;

#define local_flush_tlb_all()      arch_local_flush_tlb_all()
#define local_flush_tlb_page(addr) arch_local_flush_tlb_page(addr)
#define local_flush_tlb_range(pmap, range)                                     \
    arch_local_flush_tlb_range(pmap, range)
#define local_flush_icache_all() arch_local_flush_icache_all()

#define remote_flush_tlb_range(pmap, mask, range)                              \
    arch_remote_flush_tlb_range(pmap, mask, range)
#define remote_flush_icache_all() arch_remote_flush_icache_all()

void flush_tlb_range(struct pmap *pmap, struct range range);
void flush_tlb_page(struct pmap *pmap, vaddr_t addr);
void flush_icache_all(void);

#endif /* _NUVIX_TLB_H */
