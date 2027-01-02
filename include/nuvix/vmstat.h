#ifndef _NUVIX_VMSTAT_H
#define _NUVIX_VMSTAT_H

enum vmstat_item {
    VMSTAT_MANAGED,
    VMSTAT_FREE,

    VMSTAT_SLAB,
    VMSTAT_KMALLOC,
    VMSTAT_KSTACK,
    VMSTAT_PGTABLE,

    VMSTAT_PRIVANON,
    VMSTAT_SHANON,

    VMSTAT_CACHE,
    VMSTAT_BLOCK,
    VMSTAT_TMPFS,

    VMSTAT_CLEAN,
    VMSTAT_DIRTY,
    VMSTAT_WRITEBACK,

    VMSTAT_COUNT,
};

struct vm_meminfo {
    unsigned long total;
    unsigned long free;
    unsigned long shared;
    unsigned long buffers;
    unsigned long cached;
};

void vmstat_meminfo(struct vm_meminfo *info);

unsigned long vmstat_read(enum vmstat_item item);

void vmstat_add(enum vmstat_item item, long delta);

static inline void vmstat_inc(enum vmstat_item item)
{
    vmstat_add(item, 1);
}

static inline void vmstat_dec(enum vmstat_item item)
{
    vmstat_add(item, -1);
}

#endif
