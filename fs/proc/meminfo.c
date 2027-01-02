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
    struct vm_meminfo info;
    unsigned long available;
    unsigned long dirty = vmstat_read(VMSTAT_DIRTY);
    unsigned long writeback = vmstat_read(VMSTAT_WRITEBACK);
    unsigned long anon = vmstat_read(VMSTAT_PRIVANON);
    unsigned long slab = vmstat_read(VMSTAT_SLAB) + vmstat_read(VMSTAT_KMALLOC);
    unsigned long stacks = vmstat_read(VMSTAT_KSTACK);
    unsigned long tables = vmstat_read(VMSTAT_PGTABLE);

    (void)data;
    vmstat_meminfo(&info);
    available = info.free + MIN(mapping_reclaimable_pages(), info.total - info.free);

    meminfo_kb(buf, "MemTotal:", info.total);
    meminfo_kb(buf, "MemFree:", info.free);
    meminfo_kb(buf, "MemAvailable:", available);
    meminfo_kb(buf, "Buffers:", info.buffers);
    meminfo_kb(buf, "Cached:", info.cached);
    meminfo_kb(buf, "SwapCached:", 0);
    meminfo_kb(buf, "SwapTotal:", 0);
    meminfo_kb(buf, "SwapFree:", 0);
    meminfo_kb(buf, "Dirty:", dirty);
    meminfo_kb(buf, "Writeback:", writeback);
    meminfo_kb(buf, "AnonPages:", anon);
    meminfo_kb(buf, "Shmem:", info.shared);
    meminfo_kb(buf, "Slab:", slab);
    meminfo_kb(buf, "SReclaimable:", 0);
    meminfo_kb(buf, "SUnreclaim:", slab);
    meminfo_kb(buf, "KernelStack:", stacks);
    meminfo_kb(buf, "PageTables:", tables);
    return 0;
}

PROCFS_FILE("meminfo", 0444, meminfo_show);
