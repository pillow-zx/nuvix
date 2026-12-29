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

int cpu_init(unsigned long hart);

int cpu_local_init(void);

#ifdef CONFIG_SMP
int smp_init(void);

unsigned int online_cpus(void);

__noreturn void smp_main(void);

void cpu_boot_fail(void);

void cpu_send_resched(unsigned int cpu_id);

bool cpu_handle_ipi(void);

#else
static inline int smp_init(void)
{
    return 0;
}

static inline unsigned int online_cpus(void)
{
    return 1;
}
#endif /* CONFIG_SMP */

static inline struct cpu *this_cpu(void)
{
    return &cpus[current_cpu_id()];
}

#define halt() arch_halt()

#endif
