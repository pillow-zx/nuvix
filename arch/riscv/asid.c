#include <nuvix/atomic.h>
#include <nuvix/bitmap.h>
#include <nuvix/cpu.h>
#include <nuvix/mm.h>
#include <nuvix/module.h>
#include <nuvix/pgtable.h>
#include <nuvix/printk.h>
#include <nuvix/spinlock.h>
#include <nuvix/tlb.h>
#include <asm/riscv/csr.h>

#define MAX_ASIDS (1UL << SATP_ASID_BITS)

static_assert(CONFIG_NR_CPUS <= 64,
              "ASID CPU masks require CONFIG_NR_CPUS <= 64");

struct rvasid {
    unsigned long nr_asids;
    spinlock_t lock;
    atomic64_t generation;
    DECLARE_BITMAP(bitmap, MAX_ASIDS);
    unsigned long cursor;
    atomic64_t active[CONFIG_NR_CPUS];
    uint64_t reserved[CONFIG_NR_CPUS];
    atomic64_t flush_pending;
};

static struct rvasid rvasid;

static int asid_init(void)
{
    unsigned long old = csr_read(satp);
    unsigned long hw_mask, bits = 0;

    csr_write(satp, old | SATP_ASID_MASK);
    hw_mask = (csr_read(satp) & SATP_ASID_MASK) >> SATP_ASID_SHIFT;
    csr_write(satp, old);
    local_flush_tlb_all();

    while (bits < SATP_ASID_BITS && (hw_mask & (1UL << bits)))
        ++bits;
    if (!bits || (1UL << bits) <= nr_cpus + 1) {
        pr_info("asid: disabled (bits=%lu, cpus=%u)\n", bits, nr_cpus);
        return 0;
    }

    spin_lock_init(&rvasid.lock);
    rvasid.nr_asids = 1UL << bits;
    atomic64_set(&rvasid.generation, (int64_t)rvasid.nr_asids);
    set_bit(0, rvasid.bitmap);
    rvasid.cursor = 1;
    pr_info("asid: %lu bits (%lu ASIDs)\n", bits, rvasid.nr_asids);
    return 0;
}
MODULE_INIT(asid_init, 30);

bool asid_enabled(void)
{
    return rvasid.nr_asids != 0;
}

static bool consume_flush_pending(unsigned int cpu)
{
    uint64_t bit = 1ULL << cpu;

    return ((uint64_t)atomic64_fetch_and((int64_t)~bit, &rvasid.flush_pending) &
            bit) != 0;
}

static uint64_t asid_rollover_locked(void)
{
    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t gen;
    uint64_t all_cpus = nr_cpus >= 64 ? ~0ULL : ((1ULL << nr_cpus) - 1);

    gen = (uint64_t)atomic64_add_return((int64_t)rvasid.nr_asids,
                                        &rvasid.generation);
    if (!gen)
        gen = (uint64_t)atomic64_add_return((int64_t)rvasid.nr_asids,
                                            &rvasid.generation);

    bitmap_zero(rvasid.bitmap, rvasid.nr_asids);
    set_bit(0, rvasid.bitmap);
    for (unsigned int c = 0; c < nr_cpus; ++c) {
        uint64_t active = (uint64_t)atomic64_xchg(&rvasid.active[c], 0);

        if (active)
            rvasid.reserved[c] = active;
        if (rvasid.reserved[c])
            set_bit(rvasid.reserved[c] & mask, rvasid.bitmap);
    }
    atomic64_set_release(&rvasid.flush_pending, (int64_t)all_cpus);
    rvasid.cursor = 1;
    return gen;
}

static uint64_t asid_alloc_locked(struct mm_struct *mm, unsigned int cpu,
                                  bool *need_flush)
{
    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t ctx = (uint64_t)atomic64_read(&mm->context.asid);
    uint64_t gen = (uint64_t)atomic64_read(&rvasid.generation);

    if (!ctx || ((ctx ^ gen) & ~mask) != 0) {
        unsigned long idx =
            find_next_zero_bit(rvasid.bitmap, rvasid.nr_asids, rvasid.cursor);

        if (idx >= rvasid.nr_asids) {
            gen = asid_rollover_locked();
            idx = find_next_zero_bit(rvasid.bitmap, rvasid.nr_asids, 1);
        }
        set_bit(idx, rvasid.bitmap);
        rvasid.cursor = idx + 1;
        ctx = gen | idx;
        atomic64_set(&mm->context.asid, (int64_t)ctx);
    }
    atomic64_set(&rvasid.active[cpu], (int64_t)ctx);
    rvasid.reserved[cpu] = 0;
    *need_flush = consume_flush_pending(cpu);
    return ctx;
}

static uint64_t asid_get(struct mm_struct *mm, unsigned int cpu,
                         bool *need_flush)
{
    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t old = (uint64_t)atomic64_read(&rvasid.active[cpu]);
    uint64_t ctx = (uint64_t)atomic64_read(&mm->context.asid);
    uint64_t gen = (uint64_t)atomic64_read(&rvasid.generation);

    if (old && ctx && ((ctx ^ gen) & ~mask) == 0 &&
        (uint64_t)atomic64_cmpxchg(&rvasid.active[cpu], (int64_t)old,
                                   (int64_t)ctx) == old) {
        *need_flush = consume_flush_pending(cpu);
        return ctx;
    }

    __spin_lock(&rvasid.lock);
    ctx = asid_alloc_locked(mm, cpu, need_flush);
    __spin_unlock(&rvasid.lock);
    return ctx;
}

bool asid_switch(struct mm_struct *prev, struct mm_struct *next)
{
    unsigned int cpu = current_cpu_id();

    if (!rvasid.nr_asids)
        return false;
    if (prev == next)
        return true;
    if (!next) {
        csr_write(satp, SATP_SV39 | (kernel_pgd >> PAGE_SHIFT));
        atomic64_set_release(&rvasid.active[cpu], 0);
        return true;
    }

    bool need_flush = false;
    uint64_t ctx = asid_get(next, cpu, &need_flush);
    uint64_t asid = ctx & (rvasid.nr_asids - 1);

    (void)atomic64_fetch_or((int64_t)(1ULL << cpu), &next->cpus);
    csr_write(satp, SATP_SV39 | (asid << SATP_ASID_SHIFT) |
                        (next->pgd >> PAGE_SHIFT));
    if (need_flush)
        local_flush_tlb_all();
    return true;
}

uint16_t asid_of(struct mm_struct *mm)
{
    if (!rvasid.nr_asids)
        return 0;

    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t ctx = (uint64_t)atomic64_read(&mm->context.asid);
    uint64_t gen = (uint64_t)atomic64_read(&rvasid.generation);

    if (!ctx || ((ctx ^ gen) & ~mask) != 0)
        return 0;
    return (uint16_t)(ctx & mask);
}
