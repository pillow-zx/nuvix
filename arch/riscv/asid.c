#include <nuvix/atomic.h>
#include <nuvix/bitmap.h>
#include <nuvix/cpu.h>
#include <nuvix/module.h>
#include <nuvix/pmap.h>
#include <nuvix/printk.h>
#include <nuvix/spinlock.h>
#include <nuvix/tlb.h>
#include <asm/riscv/csr.h>

#define MAX_ASIDS (1UL << SATP_ASID_BITS)

static_assert(CONFIG_NR_CPUS <= 64,
              "ASID CPU masks require CONFIG_NR_CPUS <= 64");

struct rvasid_cpu {
    uint64_t active;
} __aligned(SMP_CACHE_BYTES);

struct rvasid {
    unsigned long nr_asids;
    uint64_t generation;
    spinlock_t lock __aligned(SMP_CACHE_BYTES);
    unsigned long cursor;
    uint64_t flush_pending;
    uint64_t reserved[CONFIG_NR_CPUS];
    DECLARE_BITMAP(bitmap, MAX_ASIDS);
};

static struct rvasid rvasid;
static struct rvasid_cpu rvasid_cpus[CONFIG_NR_CPUS];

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
    store_relaxed(&rvasid.generation, rvasid.nr_asids);
    set_bit(0, rvasid.bitmap);
    rvasid.cursor = 1;
    pr_info("asid: %lu bits (%lu ASIDs)\n", bits, rvasid.nr_asids);
    return 0;
}
EARLY_INIT(asid_init, EARLY_ORDER_ARCH);

bool asid_enabled(void)
{
    return rvasid.nr_asids != 0;
}

static bool asid_reuse_reserved(uint64_t ctx, uint64_t new_ctx)
{
    bool hit = false;

    for (unsigned int c = 0; c < nr_cpus; ++c) {
        if (rvasid.reserved[c] == ctx) {
            rvasid.reserved[c] = new_ctx;
            hit = true;
        }
    }
    return hit;
}

static uint64_t asid_rollover_locked(void)
{
    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t gen = rvasid.generation + rvasid.nr_asids;
    uint64_t all_cpus = nr_cpus >= 64 ? ~0ULL : ((1ULL << nr_cpus) - 1);

    if (!gen)
        gen = rvasid.nr_asids;
    store_release(&rvasid.generation, gen);

    bitmap_zero(rvasid.bitmap, rvasid.nr_asids);
    set_bit(0, rvasid.bitmap);
    for (unsigned int c = 0; c < nr_cpus; ++c) {
        uint64_t active = xchg(&rvasid_cpus[c].active, 0);

        if (active)
            rvasid.reserved[c] = active;
        if (rvasid.reserved[c])
            set_bit(rvasid.reserved[c] & mask, rvasid.bitmap);
    }
    rvasid.flush_pending = all_cpus;
    rvasid.cursor = 1;
    return gen;
}

static uint64_t asid_alloc_locked(struct pmap *pmap, unsigned int cpu,
                                  bool *flush)
{
    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t ctx = load_relaxed(&pmap->context.asid);
    uint64_t gen = rvasid.generation;
    uint64_t bit = 1ULL << cpu;

    if (!ctx || ((ctx ^ gen) & ~mask) != 0) {
        uint64_t reused = gen | (ctx & mask);

        if (ctx && asid_reuse_reserved(ctx, reused)) {
            ctx = reused;
        } else {
            unsigned long idx = find_next_zero_bit(
                rvasid.bitmap, rvasid.nr_asids, rvasid.cursor);

            if (idx >= rvasid.nr_asids) {
                gen = asid_rollover_locked();
                idx = find_next_zero_bit(rvasid.bitmap, rvasid.nr_asids, 1);
            }
            set_bit(idx, rvasid.bitmap);
            rvasid.cursor = idx + 1;
            ctx = gen | idx;
        }
        store_release(&pmap->context.asid, ctx);
    }
    store_relaxed(&rvasid_cpus[cpu].active, ctx);
    rvasid.reserved[cpu] = 0;
    *flush = (rvasid.flush_pending & bit) != 0;
    rvasid.flush_pending &= ~bit;
    return ctx;
}

static uint64_t asid_get(struct pmap *pmap, unsigned int cpu, bool *flush)
{
    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t old = load_relaxed(&rvasid_cpus[cpu].active);
    uint64_t ctx = load_relaxed(&pmap->context.asid);
    uint64_t gen = load_acquire(&rvasid.generation);

    if (old && ctx && ((ctx ^ gen) & ~mask) == 0 &&
        cmpxchg(&rvasid_cpus[cpu].active, old, ctx) == old) {
        *flush = false;
        return ctx;
    }

    __spin_lock(&rvasid.lock);
    ctx = asid_alloc_locked(pmap, cpu, flush);
    __spin_unlock(&rvasid.lock);
    return ctx;
}

bool asid_switch(struct pmap *next)
{
    unsigned int cpu = current_cpu_id();

    if (!rvasid.nr_asids)
        return false;
    if (!next) {
        csr_write(satp, SATP_SV39 | (kernel_pgd >> PAGE_SHIFT));
        store_release(&rvasid_cpus[cpu].active, 0);
        return true;
    }

    bool need_flush = false;
    uint64_t ctx = asid_get(next, cpu, &need_flush);
    uint64_t asid = ctx & (rvasid.nr_asids - 1);
    uint64_t bit = 1ULL << cpu;

    if (!(load_relaxed(&next->cpus) & bit))
        (void)fetch_or(&next->cpus, bit);
    csr_write(satp, SATP_SV39 | (asid << SATP_ASID_SHIFT) |
                        (next->pgd >> PAGE_SHIFT));
    if (need_flush)
        local_flush_tlb_all();
    return true;
}

uint16_t asid_of(struct pmap *pmap)
{
    if (!rvasid.nr_asids)
        return 0;

    uint64_t mask = rvasid.nr_asids - 1;
    uint64_t ctx = load_relaxed(&pmap->context.asid);
    uint64_t gen = load_acquire(&rvasid.generation);

    if (!ctx || ((ctx ^ gen) & ~mask) != 0)
        return 0;
    return ctx & mask;
}
