#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/atomic.h>
#include <nuvix/blkdev.h>
#include <nuvix/cpu.h>
#include <nuvix/mapping.h>
#include <nuvix/math.h>
#include <nuvix/preempt.h>
#include <nuvix/vmstat.h>

static struct {
    atomic64_t pages[VMSTAT_COUNT];
} __aligned(SMP_CACHE_BYTES) vmstats[CONFIG_NR_CPUS];

static unsigned long (*const readers[VMSTAT_COUNT])(void) = {
    [VMSTAT_MANAGED] = managed_pages,
    [VMSTAT_FREE] = buddy_pages,
    [VMSTAT_SLAB] = slab_pages,
    [VMSTAT_BLOCK] = blkdev_pages,
    [VMSTAT_CLEAN] = mapping_clean_pages,
    [VMSTAT_DIRTY] = mapping_dirty_pages,
};

static unsigned long vmstat_sum(enum vmstat_item item)
{
    int64_t total = 0;

    for (unsigned int cpu = 0; cpu < nr_cpus; ++cpu)
        total += atomic64_read(&vmstats[cpu].pages[item]);
    return total > 0 ? (unsigned long)total : 0;
}

unsigned long vmstat_read(enum vmstat_item item)
{
    if (WARN((unsigned int)item >= VMSTAT_COUNT, "invalid vmstat item\n"))
        return 0;
    if (readers[item])
        return readers[item]();
    return vmstat_sum(item);
}

void vmstat_add(enum vmstat_item item, long delta)
{
    if (WARN((unsigned int)item >= VMSTAT_COUNT || readers[item],
             "invalid vmstat update\n"))
        return;
    preempt_disable();
    atomic64_add(delta, &vmstats[current_cpu_id()].pages[item]);
    preempt_enable();
}

void vmstat_meminfo(struct vm_meminfo *info)
{
    unsigned long cache = vmstat_read(VMSTAT_CACHE);
    unsigned long shanon = vmstat_read(VMSTAT_SHANON);

    info->total = vmstat_read(VMSTAT_MANAGED);
    info->free = MIN(vmstat_read(VMSTAT_FREE), info->total);
    info->shared = vmstat_read(VMSTAT_TMPFS) + shanon;
    info->buffers = vmstat_read(VMSTAT_BLOCK);
    info->cached = cache - MIN(cache, info->buffers) + shanon;
}
