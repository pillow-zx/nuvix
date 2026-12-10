#include <nuvix/tlb.h>
#include <nuvix/cpu.h>
#include <nuvix/pmap.h>
#include <nuvix/preempt.h>
#include <asm/barrier.h>

void flush_tlb_range(struct pmap *pmap, struct range range)
{
    unsigned int cpu;
    uint64_t mask;

    if (range_empty(range))
        return;
    preempt_disable();
    cpu = current_cpu_id();
    smp_mb();
    mask = load_relaxed(&pmap->cpus);
    if (mask & (1ULL << cpu))
        local_flush_tlb_range(pmap, range);
#ifdef CONFIG_SMP
    mask &= ~(1ULL << cpu);
    if (mask)
        remote_flush_tlb_range(pmap, mask, range);
#endif
    preempt_enable();
}

void flush_tlb_page(struct pmap *pmap, vaddr_t addr)
{
    flush_tlb_range(pmap, RANGE_INIT(addr, addr + PAGE_SIZE));
}

void flush_icache_all(void)
{
    local_flush_icache_all();
    IFDEF(CONFIG_SMP, remote_flush_icache_all());
}
