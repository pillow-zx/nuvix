#include <nuvix/assert.h>
#include <nuvix/bitmap.h>
#include <nuvix/cpu.h>
#include <nuvix/task.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/page.h>
#include <nuvix/preempt.h>
#include <asm/barrier.h>
#include <asm/riscv/smp.h>
#include <asm/riscv/sbi.h>
#include <asm/riscv/tlb.h>

extern char smp_entry[];

static struct cpu_boot_data boot_data[CONFIG_NR_CPUS];

long arch_send_ipi(unsigned int cpu_id)
{
    smp_mb();
    return sbi_send_ipi(1UL, cpus[cpu_id].hart_id).error;
}

static_assert(CONFIG_NR_CPUS <= 64,
              "SMP CPU masks require CONFIG_NR_CPUS <= 64");

static void remote_flush(uint64_t cpumask, bool icache, vaddr_t start,
                         size_t size, uint16_t asid)
{
    unsigned long base = ~0UL;
    bool more;

    if (nr_cpus < 2 || !cpumask)
        return;
    for (unsigned int i = 0; i < nr_cpus; ++i)
        if (cpumask & (1ULL << i))
            base = MIN(base, cpus[i].hart_id);

    smp_mb();
    do {
        unsigned long mask = 0;
        unsigned long next = ~0UL;
        long ret;

        more = false;
        for (unsigned int i = 0; i < nr_cpus; ++i) {
            unsigned long hart = cpus[i].hart_id;

            if (!(cpumask & (1ULL << i)) || hart < base)
                continue;
            if (hart - base < BITS_PER_LONG) {
                mask |= 1UL << (hart - base);
            } else {
                next = MIN(next, hart);
                more = true;
            }
        }
        if (base == ~0UL) {
            --base;
            mask <<= 1;
        }
        if (icache)
            ret = sbi_remote_fence_i(mask, base).error;
        else if (asid)
            ret = sbi_remote_sfence_vma_asid(mask, base, start, size, asid)
                      .error;
        else
            ret = sbi_remote_sfence_vma(mask, base, start, size).error;
        Assert(!ret, "SBI %s flush failed (base=%#lx mask=%#lx error=%ld)\n",
               icache ? "I-cache" : "TLB", base, mask, ret);
        base = next;
    } while (more);
}

void arch_remote_flush_tlb_mm(struct mm_struct *mm, uint64_t cpumask)
{
    remote_flush(cpumask, false, 0, 0, arch_mm_asid(mm));
}

void arch_remote_flush_tlb_range(struct mm_struct *mm, uint64_t cpumask,
                                 struct range range)
{
    size_t size = range_len(range);
    uint16_t asid = arch_mm_asid(mm);

    if (!size || size > TLB_FLUSH_RANGE_MAX)
        remote_flush(cpumask, false, 0, 0, asid);
    else
        remote_flush(cpumask, false, range.start, size, asid);
}

void arch_remote_flush_icache_all(void)
{
    uint64_t cpumask = nr_cpus >= 64 ? ~0ULL : ((1ULL << nr_cpus) - 1);

    preempt_disable();
    cpumask &= ~(1ULL << current_cpu_id());
    remote_flush(cpumask, true, 0, 0, 0);
    preempt_enable();
}

long arch_start_cpu(unsigned int cpu_id, struct task *idle)
{
    struct cpu_boot_data *data = &boot_data[cpu_id];

    data->task = idle;
    data->stack = (unsigned long)idle->kstack + KSTACK_SIZE;
    data->satp = csr_read(satp);
    smp_mb();
    return sbi_hart_start(cpus[cpu_id].hart_id, __pa((vaddr_t)smp_entry),
                          __pa((vaddr_t)data))
        .error;
}
