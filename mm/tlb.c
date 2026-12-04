#include <nuvix/tlb.h>
#include <nuvix/cpu.h>
#include <nuvix/mm.h>
#include <nuvix/preempt.h>
#include <asm/barrier.h>

void flush_tlb_mm(struct mm_struct *mm)
{
    unsigned int cpu;
    uint64_t mask;

    preempt_disable();
    cpu = current_cpu_id();
    smp_mb();
    mask = (uint64_t)atomic64_read(&mm->cpus);
    if (mask & (1ULL << cpu))
        local_flush_tlb_mm(mm);
#ifdef CONFIG_SMP
    mask &= ~(1ULL << cpu);
    if (mask)
        remote_flush_tlb_mm(mm, mask);
#endif
    preempt_enable();
}

void flush_tlb_range(struct mm_struct *mm, struct range range)
{
    unsigned int cpu;
    uint64_t mask;

    if (range_empty(range))
        return;
    preempt_disable();
    cpu = current_cpu_id();
    smp_mb();
    mask = (uint64_t)atomic64_read(&mm->cpus);
    if (mask & (1ULL << cpu))
        local_flush_tlb_range(mm, range);
#ifdef CONFIG_SMP
    mask &= ~(1ULL << cpu);
    if (mask)
        remote_flush_tlb_range(mm, mask, range);
#endif
    preempt_enable();
}

void flush_tlb_page(struct mm_struct *mm, vaddr_t addr)
{
    flush_tlb_range(mm, RANGE_INIT(addr, addr + PAGE_SIZE));
}

void flush_icache_all(void)
{
    local_flush_icache_all();
    IFDEF(CONFIG_SMP, remote_flush_icache_all());
}
