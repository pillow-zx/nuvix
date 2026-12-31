#ifndef _NUVIX_CPU_H
#define _NUVIX_CPU_H

#include <nuvix/task.h>
#include <nuvix/atomic.h>
#include <nuvix/trace.h>
#include <asm/cpu.h>

struct cpu {
    unsigned long hart_id;
    IFDEF(CONFIG_SMP, atomic_t ipi_pending);
    unsigned int irq_depth;
    uint64_t next_tick;
    IFDEF(CONFIG_TRACE_CPURING, struct trace_ring ring);
} __aligned(SMP_CACHE_BYTES);

extern struct cpu cpus[CONFIG_NR_CPUS];
extern unsigned int nr_cpus;

#ifdef CONFIG_SMP
__noreturn void smp_main(void);

bool cpu_handle_ipi(void);
#endif /* CONFIG_SMP */

static inline struct cpu *this_cpu(void)
{
    return &cpus[current_cpu_id()];
}

#define halt() arch_halt()

#endif
