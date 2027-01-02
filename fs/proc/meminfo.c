#include <nuvix/layout.h>
#include <nuvix/mapping.h>
#include <nuvix/math.h>
#include <nuvix/procfs.h>
#include <nuvix/vmstat.h>

static void meminfo_kb(struct procfs_buf *buf, const char *name,
                       unsigned long pages)
{
    procfs_printf(buf, "%-16s%8lu kB\n", name, pages * (PAGE_SIZE / 1024));
}

static int meminfo_show(struct procfs_buf *buf, void *data)
{
    unsigned long total = vmstat_read(VMSTAT_MANAGED);
    unsigned long free = MIN(vmstat_read(VMSTAT_FREE), total);
    unsigned long available = free + MIN(mapping_reclaimable_pages(), total - free);
    unsigned long cache = vmstat_read(VMSTAT_CACHE);
    unsigned long buffers = vmstat_read(VMSTAT_BLOCK);
    unsigned long shared = vmstat_read(VMSTAT_SHANON);
    unsigned long cached = cache - MIN(cache, buffers) + shared;
    unsigned long shmem = vmstat_read(VMSTAT_TMPFS) + shared;
    unsigned long dirty = vmstat_read(VMSTAT_DIRTY);
    unsigned long writeback = vmstat_read(VMSTAT_WRITEBACK);
    unsigned long anon = vmstat_read(VMSTAT_PRIVANON);
    unsigned long slab = vmstat_read(VMSTAT_SLAB) + vmstat_read(VMSTAT_KMALLOC);
    unsigned long stacks = vmstat_read(VMSTAT_KSTACK);
    unsigned long tables = vmstat_read(VMSTAT_PGTABLE);

    (void)data;
    meminfo_kb(buf, "MemTotal:", total);
    meminfo_kb(buf, "MemFree:", free);
    meminfo_kb(buf, "MemAvailable:", available);
    meminfo_kb(buf, "Buffers:", buffers);
    meminfo_kb(buf, "Cached:", cached);
    meminfo_kb(buf, "SwapCached:", 0);
    meminfo_kb(buf, "SwapTotal:", 0);
    meminfo_kb(buf, "SwapFree:", 0);
    meminfo_kb(buf, "Dirty:", dirty);
    meminfo_kb(buf, "Writeback:", writeback);
    meminfo_kb(buf, "AnonPages:", anon);
    meminfo_kb(buf, "Shmem:", shmem);
    meminfo_kb(buf, "Slab:", slab);
    meminfo_kb(buf, "KernelStack:", stacks);
    meminfo_kb(buf, "PageTables:", tables);
    return 0;
}

PROCFS_FILE("meminfo", 0444, meminfo_show);
